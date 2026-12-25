/*  PCSX-Revolution - PS Emulator for Nintendo Wii
 *  Copyright (C) 2009-2010  PCSX-Revolution Dev Team
 *
 *  PCSX-Revolution is free software: you can redistribute it and/or
 *  modify it under the terms of the GNU General Public License as
 *  published by the Free Software Foundation, either version 2 of the
 *  License, or (at your option) any later version.
 *
 *  PCSX-Revolution is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 *  See the GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with PCSX-Revolution. If not, see <http://www.gnu.org/licenses/>.
 */

/*
* GTE functions.
*/

#include "gte.h"
#include "psxmem.h"

// MIPS platforms have hardware divider, faster than 64KB LUT + UNR algo
#if defined(__mips__)
#define GTE_USE_NATIVE_DIVIDE
#endif

// (This is a backported optimization from PCSX Rearmed -senquack)
// On slower platforms, bounds-check is disabled on some calculations,
//  for now only some involving far colors. The overflow results from these
//  would likely never be used and just waste cycles. Overflow flags are
//  still set for other calculations.
#if !(defined(__arm__) || defined(__mips__))
#define PARANOID_OVERFLOW_CHECKING
#endif

#define VX(n) (n < 3 ? psxRegs.CP2D.p[n << 1].sw.l : psxRegs.CP2D.p[9].sw.l)
#define VY(n) (n < 3 ? psxRegs.CP2D.p[n << 1].sw.h : psxRegs.CP2D.p[10].sw.l)
#define VZ(n) (n < 3 ? psxRegs.CP2D.p[(n << 1) + 1].sw.l : psxRegs.CP2D.p[11].sw.l)
#define MX11(n) (n < 3 ? psxRegs.CP2C.p[(n << 3)].sw.l : 0)
#define MX12(n) (n < 3 ? psxRegs.CP2C.p[(n << 3)].sw.h : 0)
#define MX13(n) (n < 3 ? psxRegs.CP2C.p[(n << 3) + 1].sw.l : 0)
#define MX21(n) (n < 3 ? psxRegs.CP2C.p[(n << 3) + 1].sw.h : 0)
#define MX22(n) (n < 3 ? psxRegs.CP2C.p[(n << 3) + 2].sw.l : 0)
#define MX23(n) (n < 3 ? psxRegs.CP2C.p[(n << 3) + 2].sw.h : 0)
#define MX31(n) (n < 3 ? psxRegs.CP2C.p[(n << 3) + 3].sw.l : 0)
#define MX32(n) (n < 3 ? psxRegs.CP2C.p[(n << 3) + 3].sw.h : 0)
#define MX33(n) (n < 3 ? psxRegs.CP2C.p[(n << 3) + 4].sw.l : 0)
#define CV1(n) (n < 3 ? (int32_t)psxRegs.CP2C.r[(n << 3) + 5] : 0)
#define CV2(n) (n < 3 ? (int32_t)psxRegs.CP2C.r[(n << 3) + 6] : 0)
#define CV3(n) (n < 3 ? (int32_t)psxRegs.CP2C.r[(n << 3) + 7] : 0)

#define fSX(n) ((psxRegs.CP2D.p)[((n) + 12)].sw.l)
#define fSY(n) ((psxRegs.CP2D.p)[((n) + 12)].sw.h)
#define fSZ(n) ((psxRegs.CP2D.p)[((n) + 17)].w.l) /* (n == 0) => SZ1; */

#define gteVXY0 (psxRegs.CP2D.r[0])
#define gteVX0  (psxRegs.CP2D.p[0].sw.l)
#define gteVY0  (psxRegs.CP2D.p[0].sw.h)
#define gteVZ0  (psxRegs.CP2D.p[1].sw.l)
#define gteVXY1 (psxRegs.CP2D.r[2])
#define gteVX1  (psxRegs.CP2D.p[2].sw.l)
#define gteVY1  (psxRegs.CP2D.p[2].sw.h)
#define gteVZ1  (psxRegs.CP2D.p[3].sw.l)
#define gteVXY2 (psxRegs.CP2D.r[4])
#define gteVX2  (psxRegs.CP2D.p[4].sw.l)
#define gteVY2  (psxRegs.CP2D.p[4].sw.h)
#define gteVZ2  (psxRegs.CP2D.p[5].sw.l)
#define gteRGB  (psxRegs.CP2D.r[6])
#define gteR    (psxRegs.CP2D.p[6].b.l)
#define gteG    (psxRegs.CP2D.p[6].b.h)
#define gteB    (psxRegs.CP2D.p[6].b.h2)
#define gteCODE (psxRegs.CP2D.p[6].b.h3)
#define gteOTZ  (psxRegs.CP2D.p[7].w.l)
#define gteIR0  (psxRegs.CP2D.p[8].sw.l)
#define gteIR1  (psxRegs.CP2D.p[9].sw.l)
#define gteIR2  (psxRegs.CP2D.p[10].sw.l)
#define gteIR3  (psxRegs.CP2D.p[11].sw.l)
#define gteSXY0 (psxRegs.CP2D.r[12])
#define gteSX0  (psxRegs.CP2D.p[12].sw.l)
#define gteSY0  (psxRegs.CP2D.p[12].sw.h)
#define gteSXY1 (psxRegs.CP2D.r[13])
#define gteSX1  (psxRegs.CP2D.p[13].sw.l)
#define gteSY1  (psxRegs.CP2D.p[13].sw.h)
#define gteSXY2 (psxRegs.CP2D.r[14])
#define gteSX2  (psxRegs.CP2D.p[14].sw.l)
#define gteSY2  (psxRegs.CP2D.p[14].sw.h)
#define gteSXYP (psxRegs.CP2D.r[15])
#define gteSXP  (psxRegs.CP2D.p[15].sw.l)
#define gteSYP  (psxRegs.CP2D.p[15].sw.h)
#define gteSZ0  (psxRegs.CP2D.p[16].w.l)
#define gteSZ1  (psxRegs.CP2D.p[17].w.l)
#define gteSZ2  (psxRegs.CP2D.p[18].w.l)
#define gteSZ3  (psxRegs.CP2D.p[19].w.l)
#define gteRGB0  (psxRegs.CP2D.r[20])
#define gteR0    (psxRegs.CP2D.p[20].b.l)
#define gteG0    (psxRegs.CP2D.p[20].b.h)
#define gteB0    (psxRegs.CP2D.p[20].b.h2)
#define gteCODE0 (psxRegs.CP2D.p[20].b.h3)
#define gteRGB1  (psxRegs.CP2D.r[21])
#define gteR1    (psxRegs.CP2D.p[21].b.l)
#define gteG1    (psxRegs.CP2D.p[21].b.h)
#define gteB1    (psxRegs.CP2D.p[21].b.h2)
#define gteCODE1 (psxRegs.CP2D.p[21].b.h3)
#define gteRGB2  (psxRegs.CP2D.r[22])
#define gteR2    (psxRegs.CP2D.p[22].b.l)
#define gteG2    (psxRegs.CP2D.p[22].b.h)
#define gteB2    (psxRegs.CP2D.p[22].b.h2)
#define gteCODE2 (psxRegs.CP2D.p[22].b.h3)
#define gteRES1  (psxRegs.CP2D.r[23])
#define gteMAC0  (((int32_t *)psxRegs.CP2D.r)[24])
#define gteMAC1  (((int32_t *)psxRegs.CP2D.r)[25])
#define gteMAC2  (((int32_t *)psxRegs.CP2D.r)[26])
#define gteMAC3  (((int32_t *)psxRegs.CP2D.r)[27])
#define gteIRGB  (psxRegs.CP2D.r[28])
#define gteORGB  (psxRegs.CP2D.r[29])
#define gteLZCS  (psxRegs.CP2D.r[30])
#define gteLZCR  (psxRegs.CP2D.r[31])

#define gteR11R12 (((int32_t *)psxRegs.CP2C.r)[0])
#define gteR22R23 (((int32_t *)psxRegs.CP2C.r)[2])
#define gteR11 (psxRegs.CP2C.p[0].sw.l)
#define gteR12 (psxRegs.CP2C.p[0].sw.h)
#define gteR13 (psxRegs.CP2C.p[1].sw.l)
#define gteR21 (psxRegs.CP2C.p[1].sw.h)
#define gteR22 (psxRegs.CP2C.p[2].sw.l)
#define gteR23 (psxRegs.CP2C.p[2].sw.h)
#define gteR31 (psxRegs.CP2C.p[3].sw.l)
#define gteR32 (psxRegs.CP2C.p[3].sw.h)
#define gteR33 (psxRegs.CP2C.p[4].sw.l)
#define gteTRX (((int32_t *)psxRegs.CP2C.r)[5])
#define gteTRY (((int32_t *)psxRegs.CP2C.r)[6])
#define gteTRZ (((int32_t *)psxRegs.CP2C.r)[7])
#define gteL11 (psxRegs.CP2C.p[8].sw.l)
#define gteL12 (psxRegs.CP2C.p[8].sw.h)
#define gteL13 (psxRegs.CP2C.p[9].sw.l)
#define gteL21 (psxRegs.CP2C.p[9].sw.h)
#define gteL22 (psxRegs.CP2C.p[10].sw.l)
#define gteL23 (psxRegs.CP2C.p[10].sw.h)
#define gteL31 (psxRegs.CP2C.p[11].sw.l)
#define gteL32 (psxRegs.CP2C.p[11].sw.h)
#define gteL33 (psxRegs.CP2C.p[12].sw.l)
#define gteRBK (((int32_t *)psxRegs.CP2C.r)[13])
#define gteGBK (((int32_t *)psxRegs.CP2C.r)[14])
#define gteBBK (((int32_t *)psxRegs.CP2C.r)[15])
#define gteLR1 (psxRegs.CP2C.p[16].sw.l)
#define gteLR2 (psxRegs.CP2C.p[16].sw.h)
#define gteLR3 (psxRegs.CP2C.p[17].sw.l)
#define gteLG1 (psxRegs.CP2C.p[17].sw.h)
#define gteLG2 (psxRegs.CP2C.p[18].sw.l)
#define gteLG3 (psxRegs.CP2C.p[18].sw.h)
#define gteLB1 (psxRegs.CP2C.p[19].sw.l)
#define gteLB2 (psxRegs.CP2C.p[19].sw.h)
#define gteLB3 (psxRegs.CP2C.p[20].sw.l)
#define gteRFC (((int32_t *)psxRegs.CP2C.r)[21])
#define gteGFC (((int32_t *)psxRegs.CP2C.r)[22])
#define gteBFC (((int32_t *)psxRegs.CP2C.r)[23])
#define gteOFX (((int32_t *)psxRegs.CP2C.r)[24])
#define gteOFY (((int32_t *)psxRegs.CP2C.r)[25])

// senquack - gteH register is uint16_t, not int16_t, and used in GTE that way.
//  HOWEVER when read back by CPU using CFC2, it will be incorrectly
//  sign-extended by bug in original hardware, according to Nocash docs
//  GTE section 'Screen Offset and Distance'. The emulator does this
//  sign extension when it is loaded to GTE by CTC2.
//#define gteH   (psxRegs.CP2C.p[26].sw.l)
#define gteH   (psxRegs.CP2C.p[26].w.l)

#define gteDQA (psxRegs.CP2C.p[27].sw.l)
#define gteDQB (((int32_t *)psxRegs.CP2C.r)[28])
#define gteZSF3 (psxRegs.CP2C.p[29].sw.l)
#define gteZSF4 (psxRegs.CP2C.p[30].sw.l)
#define gteFLAG (psxRegs.CP2C.r[31])

// Some GTE instructions encode various parameters in their 32-bit opcode.
//  Rather than passing the opcode value through the psxRegisters 'opcode'
//  field, we pass it to GTE funcs as an argument *pre-shifted* right by 10
//  places. This allows dynarecs to emit faster calls to GTE functions.
//  These helper macros interpret this pre-shifted opcode argument.
#define GTE_SF(op) ((op >>  9)  & 1)
#define GTE_MX(op) ((op >>  7)  & 3)
#define GTE_V(op)  ((op >>  5)  & 3)
#define GTE_CV(op) ((op >>  3)  & 3)
#define GTE_LM(op) ((op >>  0)  & 1)

//senquack-Don't try to optimize return value to int32_t like PCSX Rearmed did here:
//it's why as of Nov. 2016, PC build has gfx glitches in 1st level of 'Driver'
INLINE int64_t BOUNDS(int64_t n_value, int64_t n_max, int n_maxflag, int64_t n_min, int n_minflag) {
	if (n_value > n_max) {
		gteFLAG |= n_maxflag;
	} else if (n_value < n_min) {
		gteFLAG |= n_minflag;
	}
	return n_value;
}

INLINE int32_t LIM(int32_t value, int32_t max, int32_t min, uint32_t flag) {
	int32_t ret = value;
	if (value > max) {
		gteFLAG |= flag;
		ret = max;
	} else if (value < min) {
		gteFLAG |= flag;
		ret = min;
	}
	return ret;
}

#define A1(a) BOUNDS((a), 0x7fffffff, (1 << 30), -(int64_t)0x80000000, (1 << 31) | (1 << 27))
#define A2(a) BOUNDS((a), 0x7fffffff, (1 << 29), -(int64_t)0x80000000, (1 << 31) | (1 << 26))
#define A3(a) BOUNDS((a), 0x7fffffff, (1 << 28), -(int64_t)0x80000000, (1 << 31) | (1 << 25))
#define limB1(a, l) LIM((a), 0x7fff, -0x8000 * !l, (1 << 31) | (1 << 24))
#define limB2(a, l) LIM((a), 0x7fff, -0x8000 * !l, (1 << 31) | (1 << 23))
#define limB3(a, l) LIM((a), 0x7fff, -0x8000 * !l, (1 << 22) )
#define limC1(a) LIM((a), 0x00ff, 0x0000, (1 << 21) )
#define limC2(a) LIM((a), 0x00ff, 0x0000, (1 << 20) )
#define limC3(a) LIM((a), 0x00ff, 0x0000, (1 << 19) )
#define limD(a) LIM((a), 0xffff, 0x0000, (1 << 31) | (1 << 18))

INLINE uint32_t limE(uint32_t result) {
	if (result > 0x1ffff) {
		gteFLAG |= (1 << 31) | (1 << 17);
		return 0x1ffff;
	}

	return result;
}

#define F(a) BOUNDS((a), 0x7fffffff, (1 << 31) | (1 << 16), -(int64_t)0x80000000, (1 << 31) | (1 << 15))
#define limG1(a) LIM((a), 0x3ff, -0x400, (1 << 31) | (1 << 14))
#define limG2(a) LIM((a), 0x3ff, -0x400, (1 << 31) | (1 << 13))
//Fix for Valkyrie Profile crash loading world map
// (PCSX Rearmed commit 7384197d8a5fd20a4d94f3517a6462f7fe86dd4c
//  'seems to work, unverified value')
//#define limH(a) LIM((a), 0xfff, 0x000, (1 << 12))
#define limH(a) LIM((a), 0x1000, 0x0000, (1 << 12))


#ifdef PARANOID_OVERFLOW_CHECKING
#define A1U A1
#define A2U A2
#define A3U A3
#else
// Any calculation explicitly using these forms of A1/A2/A3 indicates
//  these checks are very unlikely to be useful would just waste cycles
#define A1U(x) (x)
#define A2U(x) (x)
#define A3U(x) (x)
#endif

//senquack - n param should be unsigned (will be 'gteH' reg which is uint16_t)
#ifdef GTE_USE_NATIVE_DIVIDE
INLINE uint32_t DIVIDE(uint16_t n, uint16_t d) {
	if (n < d * 2) {
		return ((uint32_t)n << 16) / d;
	}
	return 0xffffffff;
}
#else
#include "gte_divide.h"
#endif // GTE_USE_NATIVE_DIVIDE

//senquack - Applied fixes from PCSX Rearmed 7384197d8a5fd20a4d94f3517a6462f7fe86dd4c
// Case 28 now falls through to case 29, and don't return 0 for case 30
// Fixes main menu freeze in 'Lego Racers'
uint32_t gtecalcMFC2(int reg) {
	switch(reg) {
		case 1:
		case 3:
		case 5:
		case 8:
		case 9:
		case 10:
		case 11:
			psxRegs.CP2D.r[reg] = (int32_t)psxRegs.CP2D.p[reg].sw.l;
			break;

		case 7:
		case 16:
		case 17:
		case 18:
		case 19:
			psxRegs.CP2D.r[reg] = (uint32_t)psxRegs.CP2D.p[reg].w.l;
			break;

		case 15:
			psxRegs.CP2D.r[reg] = gteSXY2;
			break;

		case 28:
		case 29:
			psxRegs.CP2D.r[reg] = LIM(gteIR1 >> 7, 0x1f, 0, 0) |
									(LIM(gteIR2 >> 7, 0x1f, 0, 0) << 5) |
									(LIM(gteIR3 >> 7, 0x1f, 0, 0) << 10);
			break;
	}
	return psxRegs.CP2D.r[reg];
}

//senquack - Applied fixes from PCSX Rearmed 7384197d8a5fd20a4d94f3517a6462f7fe86dd4c
// Don't block writing to regs 7,29 despite Nocash listing them as read-only.
// Fixes disappearing elements in 'Motor Toon' game series.
void gtecalcMTC2(uint32_t value, int reg) {
	switch (reg) {
		case 15:
			gteSXY0 = gteSXY1;
			gteSXY1 = gteSXY2;
			gteSXY2 = value;
			gteSXYP = value;
			break;

		case 28:
			gteIRGB = value;
			gteIR1 = (value & 0x1f) << 7;
			gteIR2 = (value & 0x3e0) << 2;
			gteIR3 = (value & 0x7c00) >> 3;
			break;

		case 30:
			{
				int a;
				gteLZCS = value;

				a = gteLZCS;
				if (a > 0) {
					int i;
					for (i = 31; (a & (1 << i)) == 0 && i >= 0; i--);
					gteLZCR = 31 - i;
				} else if (a < 0) {
					int i;
					a ^= 0xffffffff;
					for (i=31; (a & (1 << i)) == 0 && i >= 0; i--);
					gteLZCR = 31 - i;
				} else {
					gteLZCR = 32;
				}
			}
			break;

		case 31:
			return;

		default:
			psxRegs.CP2D.r[reg] = value;
	}
}

void gtecalcCTC2(uint32_t value, int reg) {
	switch (reg) {
		case 4:
		case 12:
		case 20:
		case 26:
		case 27:
		case 29:
		case 30:
			value = (int32_t)(int16_t)value;
			break;

		case 31:
			value = value & 0x7ffff000;
			if (value & 0x7f87e000) value |= 0x80000000;
			break;
	}

	psxRegs.CP2C.r[reg] = value;
}

void gteMFC2(void) {
	psxRegs.cycle += 1;
	if (!_Rt_) return;
	psxRegs.GPR.r[_Rt_] = gtecalcMFC2(_Rd_);
}

void gteCFC2(void) {
	psxRegs.cycle += 1;
	if (!_Rt_) return;
	psxRegs.GPR.r[_Rt_] = psxRegs.CP2C.r[_Rd_];
}

void gteMTC2(void) {
	gtecalcMTC2(psxRegs.GPR.r[_Rt_], _Rd_);
}

void gteCTC2(void) {
	gtecalcCTC2(psxRegs.GPR.r[_Rt_], _Rd_);
}

#define _oB_ (psxRegs.GPR.r[_Rs_] + _Imm_)

void gteLWC2(void) {
	gtecalcMTC2(psxMemRead32(_oB_), _Rt_);
}

void gteSWC2(void) {
	//psxRegs.cycle += 1;
	psxMemWrite32(_oB_, gtecalcMFC2(_Rt_));
}

/* X7 Game: RTPS and RTPT worked out in registers and stored once at the
 * end, flags included. The original functions (now *_ref, kept for the
 * X7_GTE_SELFTEST builds, which compare the two on every call) keep every
 * intermediate in psxRegs, test most limits on 64-bit values and store MAC,
 * IR and FLAG as they go: about three times the instructions.
 *
 * Why the 32-bit forms are exact:
 * - ((TR << 12) + sum) >> 12 is TR + (sum >> 12), and sum >> 12 fits 32 bits
 *   (the sum of three 16x16 products has 33). MAC is its low 32 bits either
 *   way; limit A is the signed overflow of that one addition, upwards when
 *   TR is positive (|sum >> 12| is below 2^21).
 * - (OFX + IR * q) >> 16 fits 32 bits (the sum has 35). The sum leaves 32
 *   bits (limit F) exactly when that is outside -0x8000..0x7fff.
 * - (DQB + DQA * q) >> 12 fits 32 bits, and the sum leaves 32 bits exactly
 *   when that is outside -0x80000..0x7ffff.
 * - DIVIDE's quotient is below 0x20000 whenever H < 2 * SZ, so limit E is
 *   its other branch. */
#ifndef GTE_FAST_RTP
#define GTE_FAST_RTP 1
#endif

static void gteRTPS_ref(void);
static void gteRTPT_ref(void);

#if GTE_FAST_RTP
/* The three kinds of sums, as the low 32 bits of the shifted 64-bit result.
 * With the DSP ASE the sum stays in an accumulator and EXTR.W takes the
 * shifted word out of it (GCC otherwise multiplies 64 bits by 64 for
 * IR * q and assembles the shift from HI and LO through the stack). */
#if defined(__mips_dsp) && !defined(GTE_NO_DSP)
typedef long long gte_a64;
#define GTE_DOT12(a, x, b, y, c, z) \
	__builtin_mips_extr_w(__builtin_mips_madd(__builtin_mips_madd(__builtin_mips_mult((a), (x)), (b), (y)), (c), (z)), 12)
#define GTE_MULADD_SH(base, a, b, sh) \
	__builtin_mips_extr_w(__builtin_mips_madd((gte_a64)(int32_t)(base), (a), (b)), (sh))
#else
#define GTE_DOT12(a, x, b, y, c, z) \
	((int32_t)(((int64_t)(a) * (x) + (int64_t)(b) * (y) + (int64_t)(c) * (z)) >> 12))
#define GTE_MULADD_SH(base, a, b, sh) \
	((int32_t)(((int64_t)(int32_t)(base) + (int64_t)(a) * (b)) >> (sh)))
#endif

#define RTP_CONSTS \
	const int32_t r11 = gteR11, r12 = gteR12, r13 = gteR13; \
	const int32_t r21 = gteR21, r22 = gteR22, r23 = gteR23; \
	const int32_t r31 = gteR31, r32 = gteR32, r33 = gteR33; \
	const int32_t trx = gteTRX, try_ = gteTRY, trz = gteTRZ; \
	const int32_t ofx = gteOFX, ofy = gteOFY; \
	const uint32_t h = gteH; \
	uint32_t flag = 0; \
	int32_t m1, m2, m3, i1, i2, i3; \
	int32_t q;

/* MAC = TR + (sum >> 12), with limit A's flags (up: bit 30 - n, down: bit 31
 * and bit 27 - n) */
#define RTP_MAC(m, tr, a, b, c, vx, vy, vz, n) \
	{ \
		const int32_t s_ = GTE_DOT12(a, vx, b, vy, c, vz); \
		m = (int32_t)((uint32_t)(tr) + (uint32_t)s_); \
		if (__builtin_expect(((m ^ (tr)) & (m ^ s_)) < 0, 0)) \
			flag |= (tr) > 0 ? (1u << (30 - (n))) : ((1u << 31) | (1u << (27 - (n)))); \
	}

/* one vertex: MAC1-3 and IR1-3 into m1-m3 and i1-i3, the quotient into q,
 * and its SX, SY, SZ */
#define RTP_VERTEX(vx_, vy_, vz_, sx_, sy_, sz_) \
	{ \
		const int32_t vx = (vx_), vy = (vy_), vz = (vz_); \
		int32_t x, y, z; \
		RTP_MAC(m1, trx, r11, r12, r13, vx, vy, vz, 0) \
		RTP_MAC(m2, try_, r21, r22, r23, vx, vy, vz, 1) \
		RTP_MAC(m3, trz, r31, r32, r33, vx, vy, vz, 2) \
		i1 = m1; \
		if (__builtin_expect((uint32_t)(m1 + 0x8000) > 0xffff, 0)) { \
			flag |= (1u << 31) | (1u << 24); \
			i1 = m1 < 0 ? -0x8000 : 0x7fff; \
		} \
		i2 = m2; \
		if (__builtin_expect((uint32_t)(m2 + 0x8000) > 0xffff, 0)) { \
			flag |= (1u << 31) | (1u << 23); \
			i2 = m2 < 0 ? -0x8000 : 0x7fff; \
		} \
		i3 = m3; \
		z = m3; \
		if (__builtin_expect((uint32_t)m3 > 0x7fff, 0)) { \
			if (m3 < -0x8000) { \
				i3 = -0x8000; \
				flag |= 1u << 22; \
			} else if (m3 > 0x7fff) { \
				i3 = 0x7fff; \
				flag |= 1u << 22; \
			} \
			if (m3 < 0) { \
				z = 0; \
				flag |= (1u << 31) | (1u << 18); \
			} else if (m3 > 0xffff) { \
				z = 0xffff; \
				flag |= (1u << 31) | (1u << 18); \
			} \
		} \
		if (__builtin_expect(h < (uint32_t)z * 2, 1)) { \
			q = (int32_t)((h << 16) / (uint32_t)z); \
		} else { \
			q = 0x1ffff; \
			flag |= (1u << 31) | (1u << 17); \
		} \
		x = GTE_MULADD_SH(ofx, i1, q, 16); \
		if (__builtin_expect((uint32_t)(x + 0x400) > 0x7ff, 0)) { \
			if (x > 0x7fff) \
				flag |= (1u << 31) | (1u << 16); \
			else if (x < -0x8000) \
				flag |= (1u << 31) | (1u << 15); \
			flag |= (1u << 31) | (1u << 14); \
			x = x < 0 ? -0x400 : 0x3ff; \
		} \
		y = GTE_MULADD_SH(ofy, i2, q, 16); \
		if (__builtin_expect((uint32_t)(y + 0x400) > 0x7ff, 0)) { \
			if (y > 0x7fff) \
				flag |= (1u << 31) | (1u << 16); \
			else if (y < -0x8000) \
				flag |= (1u << 31) | (1u << 15); \
			flag |= (1u << 31) | (1u << 13); \
			y = y < 0 ? -0x400 : 0x3ff; \
		} \
		sx_ = x; sy_ = y; sz_ = z; \
	}

/* MAC0 and IR0 from the last quotient */
#define RTP_DQ(mac0_, ir0_) \
	{ \
		const int32_t dqb_ = gteDQB, dqa_ = gteDQA; \
		int32_t i0 = GTE_MULADD_SH(dqb_, dqa_, q, 12); \
		if (__builtin_expect((uint32_t)i0 > 0x1000, 0)) { \
			if (i0 > 0x7ffff) \
				flag |= (1u << 31) | (1u << 16); \
			else if (i0 < -0x80000) \
				flag |= (1u << 31) | (1u << 15); \
			flag |= 1u << 12; \
			i0 = i0 < 0 ? 0 : 0x1000; \
		} \
		mac0_ = (int32_t)((uint32_t)dqb_ + (uint32_t)dqa_ * (uint32_t)q); ir0_ = i0; \
	}

static void gteRTPS_fast(void)
{
	RTP_CONSTS
	int32_t x2, y2, z3, mac0, ir0;

	RTP_VERTEX(gteVX0, gteVY0, gteVZ0, x2, y2, z3)
	RTP_DQ(mac0, ir0)

	psxRegs.cycle += 15;
	gteFLAG = flag;
	gteMAC1 = m1;
	gteMAC2 = m2;
	gteMAC3 = m3;
	gteIR1 = i1;
	gteIR2 = i2;
	gteIR3 = i3;
	gteSZ0 = gteSZ1;
	gteSZ1 = gteSZ2;
	gteSZ2 = gteSZ3;
	gteSZ3 = z3;
	gteSXY0 = gteSXY1;
	gteSXY1 = gteSXY2;
	gteSX2 = x2;
	gteSY2 = y2;
	gteMAC0 = mac0;
	gteIR0 = ir0;
}

static void gteRTPT_fast(void)
{
	RTP_CONSTS
	int32_t x0, y0, z1, x1, y1, z2, x2, y2, z3, mac0, ir0;

	RTP_VERTEX(gteVX0, gteVY0, gteVZ0, x0, y0, z1)
	RTP_VERTEX(gteVX1, gteVY1, gteVZ1, x1, y1, z2)
	RTP_VERTEX(gteVX2, gteVY2, gteVZ2, x2, y2, z3)
	RTP_DQ(mac0, ir0)

	psxRegs.cycle += 23;
	gteFLAG = flag;
	gteSZ0 = gteSZ3;
	gteSZ1 = z1;
	gteSZ2 = z2;
	gteSZ3 = z3;
	gteSX0 = x0;
	gteSY0 = y0;
	gteSX1 = x1;
	gteSY1 = y1;
	gteSX2 = x2;
	gteSY2 = y2;
	gteMAC1 = m1;
	gteMAC2 = m2;
	gteMAC3 = m3;
	gteIR1 = i1;
	gteIR2 = i2;
	gteIR3 = i3;
	gteMAC0 = mac0;
	gteIR0 = ir0;
}
#endif /* GTE_FAST_RTP */

#ifdef X7_GTE_SELFTEST
static void gte_selftest_call(int rtpt);
#endif

void gteRTPS(void) {
#ifdef X7_GTE_SELFTEST
	gte_selftest_call(0);
#elif GTE_FAST_RTP
	gteRTPS_fast();
#else
	gteRTPS_ref();
#endif
}

void gteRTPT(void) {
#ifdef X7_GTE_SELFTEST
	gte_selftest_call(1);
#elif GTE_FAST_RTP
	gteRTPT_fast();
#else
	gteRTPT_ref();
#endif
}

static void gteRTPS_ref(void) {
	int quotient;

#ifdef GTE_LOG
	GTE_LOG("GTE RTPS\n");
#endif
	psxRegs.cycle += 15;
	gteFLAG = 0;

	gteMAC1 = A1((((int64_t)gteTRX << 12) + ((int64_t)gteR11 * gteVX0) + ((int64_t)gteR12 * gteVY0) + ((int64_t)gteR13 * gteVZ0)) >> 12);
	gteMAC2 = A2((((int64_t)gteTRY << 12) + ((int64_t)gteR21 * gteVX0) + ((int64_t)gteR22 * gteVY0) + ((int64_t)gteR23 * gteVZ0)) >> 12);
	gteMAC3 = A3((((int64_t)gteTRZ << 12) + ((int64_t)gteR31 * gteVX0) + ((int64_t)gteR32 * gteVY0) + ((int64_t)gteR33 * gteVZ0)) >> 12);
	gteIR1 = limB1(gteMAC1, 0);
	gteIR2 = limB2(gteMAC2, 0);
	gteIR3 = limB3(gteMAC3, 0);
	gteSZ0 = gteSZ1;
	gteSZ1 = gteSZ2;
	gteSZ2 = gteSZ3;
	gteSZ3 = limD(gteMAC3);
	quotient = limE(DIVIDE(gteH, gteSZ3));
	gteSXY0 = gteSXY1;
	gteSXY1 = gteSXY2;
	gteSX2 = limG1(F((int64_t)gteOFX + ((int64_t)gteIR1 * quotient)) >> 16);
	gteSY2 = limG2(F((int64_t)gteOFY + ((int64_t)gteIR2 * quotient)) >> 16);

	//senquack - Fix glitched drawing of road surface in 'Burning Road'..
	// behavior now matches Mednafen. This also preserves the fix by Shalma
	// from prior commit f916013 for missing elements in 'Legacy of Kain:
	// Soul Reaver' (missing green plasma balls in first level).
	int64_t tmp = (int64_t)gteDQB + ((int64_t)gteDQA * quotient);
	gteMAC0 = F(tmp);
	gteIR0 = limH(tmp >> 12);
}

static void gteRTPT_ref(void) {
	int quotient;
	int v;
	int32_t vx, vy, vz;

#ifdef GTE_LOG
	GTE_LOG("GTE RTPT\n");
#endif
	psxRegs.cycle += 23;
	gteFLAG = 0;

	gteSZ0 = gteSZ3;
	for (v = 0; v < 3; v++) {
		vx = VX(v);
		vy = VY(v);
		vz = VZ(v);
		gteMAC1 = A1((((int64_t)gteTRX << 12) + ((int64_t)gteR11 * vx) + ((int64_t)gteR12 * vy) + ((int64_t)gteR13 * vz)) >> 12);
		gteMAC2 = A2((((int64_t)gteTRY << 12) + ((int64_t)gteR21 * vx) + ((int64_t)gteR22 * vy) + ((int64_t)gteR23 * vz)) >> 12);
		gteMAC3 = A3((((int64_t)gteTRZ << 12) + ((int64_t)gteR31 * vx) + ((int64_t)gteR32 * vy) + ((int64_t)gteR33 * vz)) >> 12);
		gteIR1 = limB1(gteMAC1, 0);
		gteIR2 = limB2(gteMAC2, 0);
		gteIR3 = limB3(gteMAC3, 0);
		fSZ(v) = limD(gteMAC3);
		quotient = limE(DIVIDE(gteH, fSZ(v)));
		fSX(v) = limG1(F((int64_t)gteOFX + ((int64_t)gteIR1 * quotient)) >> 16);
		fSY(v) = limG2(F((int64_t)gteOFY + ((int64_t)gteIR2 * quotient)) >> 16);
	}

	// See note in gteRTPS()
	int64_t tmp = (int64_t)gteDQB + ((int64_t)gteDQA * quotient);
	gteMAC0 = F(tmp);
	gteIR0 = limH(tmp >> 12);
}

// NOTE: 'gteop' parameter is instruction opcode shifted right 10 places.
#if GTE_FAST_RTP
/* X7 Game: MVMVA the same way as RTPS above (registers, one store at the
 * end). With the 12-bit shift MAC is CV + (sum >> 12) as there; without it
 * MAC is the low word of the 44-bit sum, and limit A that it has more. */
static void gteMVMVA_fast(uint32_t gteop)
{
	const int mx = GTE_MX(gteop), v = GTE_V(gteop), cv = GTE_CV(gteop);
	const int32_t lo = GTE_LM(gteop) ? 0 : -0x8000;
	const int32_t vx = VX(v), vy = VY(v), vz = VZ(v);
	const int32_t m11 = MX11(mx), m12 = MX12(mx), m13 = MX13(mx);
	const int32_t m21 = MX21(mx), m22 = MX22(mx), m23 = MX23(mx);
	const int32_t m31 = MX31(mx), m32 = MX32(mx), m33 = MX33(mx);
	const int32_t c1 = CV1(cv), c2 = CV2(cv), c3 = CV3(cv);
	uint32_t flag = 0;
	int32_t m1, m2, m3, i1, i2, i3;

	if (GTE_SF(gteop)) {
		RTP_MAC(m1, c1, m11, m12, m13, vx, vy, vz, 0)
		RTP_MAC(m2, c2, m21, m22, m23, vx, vy, vz, 1)
		RTP_MAC(m3, c3, m31, m32, m33, vx, vy, vz, 2)
	} else {
#define MVM_MAC0(m, c, a, b, d, n) \
		{ \
			const int64_t t_ = ((int64_t)(c) << 12) + (int64_t)(a) * vx + (int64_t)(b) * vy + (int64_t)(d) * vz; \
			m = (int32_t)t_; \
			if (__builtin_expect(t_ != m, 0)) \
				flag |= t_ > 0 ? (1u << (30 - (n))) : ((1u << 31) | (1u << (27 - (n)))); \
		}
		MVM_MAC0(m1, c1, m11, m12, m13, 0)
		MVM_MAC0(m2, c2, m21, m22, m23, 1)
		MVM_MAC0(m3, c3, m31, m32, m33, 2)
#undef MVM_MAC0
	}
	i1 = m1;
	if (m1 > 0x7fff) { i1 = 0x7fff; flag |= (1u << 31) | (1u << 24); }
	else if (m1 < lo) { i1 = lo; flag |= (1u << 31) | (1u << 24); }
	i2 = m2;
	if (m2 > 0x7fff) { i2 = 0x7fff; flag |= (1u << 31) | (1u << 23); }
	else if (m2 < lo) { i2 = lo; flag |= (1u << 31) | (1u << 23); }
	i3 = m3;
	if (m3 > 0x7fff) { i3 = 0x7fff; flag |= 1u << 22; }
	else if (m3 < lo) { i3 = lo; flag |= 1u << 22; }

	psxRegs.cycle += 8;
	gteFLAG = flag;
	gteMAC1 = m1;
	gteMAC2 = m2;
	gteMAC3 = m3;
	gteIR1 = i1;
	gteIR2 = i2;
	gteIR3 = i3;
}
#endif

static void gteMVMVA_ref(uint32_t gteop);
#ifdef X7_GTE_SELFTEST
static void gte_selftest_mvmva(uint32_t gteop);
#endif

void gteMVMVA(uint32_t gteop) {
#ifdef X7_GTE_SELFTEST
	gte_selftest_mvmva(gteop);
#elif GTE_FAST_RTP
	gteMVMVA_fast(gteop);
#else
	gteMVMVA_ref(gteop);
#endif
}

static void gteMVMVA_ref(uint32_t gteop) {
	int shift = 12 * GTE_SF(gteop);
	int mx = GTE_MX(gteop);
	int v = GTE_V(gteop);
	int cv = GTE_CV(gteop);
	int lm = GTE_LM(gteop);
	int32_t vx = VX(v);
	int32_t vy = VY(v);
	int32_t vz = VZ(v);

#ifdef GTE_LOG
	GTE_LOG("GTE MVMVA\n");
#endif
	psxRegs.cycle += 8;
	gteFLAG = 0;

	gteMAC1 = A1((((int64_t)CV1(cv) << 12) + ((int64_t)MX11(mx) * vx) + ((int64_t)MX12(mx) * vy) + ((int64_t)MX13(mx) * vz)) >> shift);
	gteMAC2 = A2((((int64_t)CV2(cv) << 12) + ((int64_t)MX21(mx) * vx) + ((int64_t)MX22(mx) * vy) + ((int64_t)MX23(mx) * vz)) >> shift);
	gteMAC3 = A3((((int64_t)CV3(cv) << 12) + ((int64_t)MX31(mx) * vx) + ((int64_t)MX32(mx) * vy) + ((int64_t)MX33(mx) * vz)) >> shift);

	gteIR1 = limB1(gteMAC1, lm);
	gteIR2 = limB2(gteMAC2, lm);
	gteIR3 = limB3(gteMAC3, lm);
}

void gteNCLIP(void) {
#ifdef GTE_LOG
	GTE_LOG("GTE NCLIP\n");
#endif
	psxRegs.cycle += 8;
	gteFLAG = 0;

	gteMAC0 = F((int64_t)gteSX0 * (gteSY1 - gteSY2) +
				gteSX1 * (gteSY2 - gteSY0) +
				gteSX2 * (gteSY0 - gteSY1));
}

void gteAVSZ3(void) {
#ifdef GTE_LOG
	GTE_LOG("GTE AVSZ3\n");
#endif
	psxRegs.cycle += 5;
	gteFLAG = 0;

	gteMAC0 = F((int64_t)gteZSF3 * (gteSZ1 + gteSZ2 + gteSZ3));
	gteOTZ = limD(gteMAC0 >> 12);
}

void gteAVSZ4(void) {
#ifdef GTE_LOG
	GTE_LOG("GTE AVSZ4\n");
#endif
	psxRegs.cycle += 6;
	gteFLAG = 0;

	gteMAC0 = F((int64_t)gteZSF4 * (gteSZ0 + gteSZ1 + gteSZ2 + gteSZ3));
	gteOTZ = limD(gteMAC0 >> 12);
}

// NOTE: 'gteop' parameter is instruction opcode shifted right 10 places.
void gteSQR(uint32_t gteop) {
	int shift = 12 * GTE_SF(gteop);
	int lm = GTE_LM(gteop);

#ifdef GTE_LOG
	GTE_LOG("GTE SQR\n");
#endif
	psxRegs.cycle += 5;
	gteFLAG = 0;

	gteMAC1 = (gteIR1 * gteIR1) >> shift;
	gteMAC2 = (gteIR2 * gteIR2) >> shift;
	gteMAC3 = (gteIR3 * gteIR3) >> shift;
	gteIR1 = limB1(gteMAC1, lm);
	gteIR2 = limB2(gteMAC2, lm);
	gteIR3 = limB3(gteMAC3, lm);
}

void gteNCCS(void) {
#ifdef GTE_LOG
	GTE_LOG("GTE NCCS\n");
#endif
	psxRegs.cycle += 17;
	gteFLAG = 0;

	gteMAC1 = ((int64_t)((int64_t)gteL11 * gteVX0) + ((int64_t)gteL12 * gteVY0) + ((int64_t)gteL13 * gteVZ0)) >> 12;
	gteMAC2 = ((int64_t)((int64_t)gteL21 * gteVX0) + ((int64_t)gteL22 * gteVY0) + ((int64_t)gteL23 * gteVZ0)) >> 12;
	gteMAC3 = ((int64_t)((int64_t)gteL31 * gteVX0) + ((int64_t)gteL32 * gteVY0) + ((int64_t)gteL33 * gteVZ0)) >> 12;
	gteIR1 = limB1(gteMAC1, 1);
	gteIR2 = limB2(gteMAC2, 1);
	gteIR3 = limB3(gteMAC3, 1);
	gteMAC1 = A1((((int64_t)gteRBK << 12) + ((int64_t)gteLR1 * gteIR1) + ((int64_t)gteLR2 * gteIR2) + ((int64_t)gteLR3 * gteIR3)) >> 12);
	gteMAC2 = A2((((int64_t)gteGBK << 12) + ((int64_t)gteLG1 * gteIR1) + ((int64_t)gteLG2 * gteIR2) + ((int64_t)gteLG3 * gteIR3)) >> 12);
	gteMAC3 = A3((((int64_t)gteBBK << 12) + ((int64_t)gteLB1 * gteIR1) + ((int64_t)gteLB2 * gteIR2) + ((int64_t)gteLB3 * gteIR3)) >> 12);
	gteIR1 = limB1(gteMAC1, 1);
	gteIR2 = limB2(gteMAC2, 1);
	gteIR3 = limB3(gteMAC3, 1);
	gteMAC1 = ((int32_t)gteR * gteIR1) >> 8;
	gteMAC2 = ((int32_t)gteG * gteIR2) >> 8;
	gteMAC3 = ((int32_t)gteB * gteIR3) >> 8;
	gteIR1 = gteMAC1;
	gteIR2 = gteMAC2;
	gteIR3 = gteMAC3;

	gteRGB0 = gteRGB1;
	gteRGB1 = gteRGB2;
	gteCODE2 = gteCODE;
	gteR2 = limC1(gteMAC1 >> 4);
	gteG2 = limC2(gteMAC2 >> 4);
	gteB2 = limC3(gteMAC3 >> 4);
}

void gteNCCT(void) {
	int v;
	int32_t vx, vy, vz;

#ifdef GTE_LOG
	GTE_LOG("GTE NCCT\n");
#endif
	psxRegs.cycle += 39;
	gteFLAG = 0;

	for (v = 0; v < 3; v++) {
		vx = VX(v);
		vy = VY(v);
		vz = VZ(v);
		gteMAC1 = ((int64_t)((int64_t)gteL11 * vx) + ((int64_t)gteL12 * vy) + ((int64_t)gteL13 * vz)) >> 12;
		gteMAC2 = ((int64_t)((int64_t)gteL21 * vx) + ((int64_t)gteL22 * vy) + ((int64_t)gteL23 * vz)) >> 12;
		gteMAC3 = ((int64_t)((int64_t)gteL31 * vx) + ((int64_t)gteL32 * vy) + ((int64_t)gteL33 * vz)) >> 12;
		gteIR1 = limB1(gteMAC1, 1);
		gteIR2 = limB2(gteMAC2, 1);
		gteIR3 = limB3(gteMAC3, 1);
		gteMAC1 = A1((((int64_t)gteRBK << 12) + ((int64_t)gteLR1 * gteIR1) + ((int64_t)gteLR2 * gteIR2) + ((int64_t)gteLR3 * gteIR3)) >> 12);
		gteMAC2 = A2((((int64_t)gteGBK << 12) + ((int64_t)gteLG1 * gteIR1) + ((int64_t)gteLG2 * gteIR2) + ((int64_t)gteLG3 * gteIR3)) >> 12);
		gteMAC3 = A3((((int64_t)gteBBK << 12) + ((int64_t)gteLB1 * gteIR1) + ((int64_t)gteLB2 * gteIR2) + ((int64_t)gteLB3 * gteIR3)) >> 12);
		gteIR1 = limB1(gteMAC1, 1);
		gteIR2 = limB2(gteMAC2, 1);
		gteIR3 = limB3(gteMAC3, 1);
		gteMAC1 = ((int32_t)gteR * gteIR1) >> 8;
		gteMAC2 = ((int32_t)gteG * gteIR2) >> 8;
		gteMAC3 = ((int32_t)gteB * gteIR3) >> 8;

		gteRGB0 = gteRGB1;
		gteRGB1 = gteRGB2;
		gteCODE2 = gteCODE;
		gteR2 = limC1(gteMAC1 >> 4);
		gteG2 = limC2(gteMAC2 >> 4);
		gteB2 = limC3(gteMAC3 >> 4);
	}
	gteIR1 = gteMAC1;
	gteIR2 = gteMAC2;
	gteIR3 = gteMAC3;
}

void gteNCDS(void) {
#ifdef GTE_LOG
	GTE_LOG("GTE NCDS\n");
#endif
	psxRegs.cycle += 19;
	gteFLAG = 0;

	gteMAC1 = ((int64_t)((int64_t)gteL11 * gteVX0) + ((int64_t)gteL12 * gteVY0) + ((int64_t)gteL13 * gteVZ0)) >> 12;
	gteMAC2 = ((int64_t)((int64_t)gteL21 * gteVX0) + ((int64_t)gteL22 * gteVY0) + ((int64_t)gteL23 * gteVZ0)) >> 12;
	gteMAC3 = ((int64_t)((int64_t)gteL31 * gteVX0) + ((int64_t)gteL32 * gteVY0) + ((int64_t)gteL33 * gteVZ0)) >> 12;
	gteIR1 = limB1(gteMAC1, 1);
	gteIR2 = limB2(gteMAC2, 1);
	gteIR3 = limB3(gteMAC3, 1);
	gteMAC1 = A1((((int64_t)gteRBK << 12) + ((int64_t)gteLR1 * gteIR1) + ((int64_t)gteLR2 * gteIR2) + ((int64_t)gteLR3 * gteIR3)) >> 12);
	gteMAC2 = A2((((int64_t)gteGBK << 12) + ((int64_t)gteLG1 * gteIR1) + ((int64_t)gteLG2 * gteIR2) + ((int64_t)gteLG3 * gteIR3)) >> 12);
	gteMAC3 = A3((((int64_t)gteBBK << 12) + ((int64_t)gteLB1 * gteIR1) + ((int64_t)gteLB2 * gteIR2) + ((int64_t)gteLB3 * gteIR3)) >> 12);
	gteIR1 = limB1(gteMAC1, 1);
	gteIR2 = limB2(gteMAC2, 1);
	gteIR3 = limB3(gteMAC3, 1);
	gteMAC1 = (((gteR << 4) * gteIR1) + (gteIR0 * limB1(A1U((int64_t)gteRFC - ((gteR * gteIR1) >> 8)), 0))) >> 12;
	gteMAC2 = (((gteG << 4) * gteIR2) + (gteIR0 * limB2(A2U((int64_t)gteGFC - ((gteG * gteIR2) >> 8)), 0))) >> 12;
	gteMAC3 = (((gteB << 4) * gteIR3) + (gteIR0 * limB3(A3U((int64_t)gteBFC - ((gteB * gteIR3) >> 8)), 0))) >> 12;
	gteIR1 = limB1(gteMAC1, 1);
	gteIR2 = limB2(gteMAC2, 1);
	gteIR3 = limB3(gteMAC3, 1);

	gteRGB0 = gteRGB1;
	gteRGB1 = gteRGB2;
	gteCODE2 = gteCODE;
	gteR2 = limC1(gteMAC1 >> 4);
	gteG2 = limC2(gteMAC2 >> 4);
	gteB2 = limC3(gteMAC3 >> 4);
}

void gteNCDT(void) {
	int v;
	int32_t vx, vy, vz;

#ifdef GTE_LOG
	GTE_LOG("GTE NCDT\n");
#endif
	psxRegs.cycle += 44;
	gteFLAG = 0;

	for (v = 0; v < 3; v++) {
		vx = VX(v);
		vy = VY(v);
		vz = VZ(v);
		gteMAC1 = ((int64_t)((int64_t)gteL11 * vx) + ((int64_t)gteL12 * vy) + ((int64_t)gteL13 * vz)) >> 12;
		gteMAC2 = ((int64_t)((int64_t)gteL21 * vx) + ((int64_t)gteL22 * vy) + ((int64_t)gteL23 * vz)) >> 12;
		gteMAC3 = ((int64_t)((int64_t)gteL31 * vx) + ((int64_t)gteL32 * vy) + ((int64_t)gteL33 * vz)) >> 12;
		gteIR1 = limB1(gteMAC1, 1);
		gteIR2 = limB2(gteMAC2, 1);
		gteIR3 = limB3(gteMAC3, 1);
		gteMAC1 = A1((((int64_t)gteRBK << 12) + ((int64_t)gteLR1 * gteIR1) + ((int64_t)gteLR2 * gteIR2) + ((int64_t)gteLR3 * gteIR3)) >> 12);
		gteMAC2 = A2((((int64_t)gteGBK << 12) + ((int64_t)gteLG1 * gteIR1) + ((int64_t)gteLG2 * gteIR2) + ((int64_t)gteLG3 * gteIR3)) >> 12);
		gteMAC3 = A3((((int64_t)gteBBK << 12) + ((int64_t)gteLB1 * gteIR1) + ((int64_t)gteLB2 * gteIR2) + ((int64_t)gteLB3 * gteIR3)) >> 12);
		gteIR1 = limB1(gteMAC1, 1);
		gteIR2 = limB2(gteMAC2, 1);
		gteIR3 = limB3(gteMAC3, 1);
		gteMAC1 = (((gteR << 4) * gteIR1) + (gteIR0 * limB1(A1U((int64_t)gteRFC - ((gteR * gteIR1) >> 8)), 0))) >> 12;
		gteMAC2 = (((gteG << 4) * gteIR2) + (gteIR0 * limB2(A2U((int64_t)gteGFC - ((gteG * gteIR2) >> 8)), 0))) >> 12;
		gteMAC3 = (((gteB << 4) * gteIR3) + (gteIR0 * limB3(A3U((int64_t)gteBFC - ((gteB * gteIR3) >> 8)), 0))) >> 12;

		gteRGB0 = gteRGB1;
		gteRGB1 = gteRGB2;
		gteCODE2 = gteCODE;
		gteR2 = limC1(gteMAC1 >> 4);
		gteG2 = limC2(gteMAC2 >> 4);
		gteB2 = limC3(gteMAC3 >> 4);
	}
	gteIR1 = limB1(gteMAC1, 1);
	gteIR2 = limB2(gteMAC2, 1);
	gteIR3 = limB3(gteMAC3, 1);
}

// NOTE: 'gteop' parameter is instruction opcode shifted right 10 places.
void gteOP(uint32_t gteop) {
	int shift = 12 * GTE_SF(gteop);
	int lm = GTE_LM(gteop);

#ifdef GTE_LOG
	GTE_LOG("GTE OP\n");
#endif
	psxRegs.cycle += 6;
	gteFLAG = 0;

	gteMAC1 = ((gteR22 * gteIR3) - (gteR33 * gteIR2)) >> shift;
	gteMAC2 = ((gteR33 * gteIR1) - (gteR11 * gteIR3)) >> shift;
	gteMAC3 = ((gteR11 * gteIR2) - (gteR22 * gteIR1)) >> shift;
	gteIR1 = limB1(gteMAC1, lm);
	gteIR2 = limB2(gteMAC2, lm);
	gteIR3 = limB3(gteMAC3, lm);
}

// NOTE: 'gteop' parameter is instruction opcode shifted right 10 places.
void gteDCPL(uint32_t gteop) {
	int lm = GTE_LM(gteop);

	int32_t RIR1 = ((int32_t)gteR * gteIR1) >> 8;
	int32_t GIR2 = ((int32_t)gteG * gteIR2) >> 8;
	int32_t BIR3 = ((int32_t)gteB * gteIR3) >> 8;

#ifdef GTE_LOG
	GTE_LOG("GTE DCPL\n");
#endif
	psxRegs.cycle += 8;
	gteFLAG = 0;

	gteMAC1 = RIR1 + ((gteIR0 * limB1(A1U((int64_t)gteRFC - RIR1), 0)) >> 12);
	gteMAC2 = GIR2 + ((gteIR0 * limB1(A2U((int64_t)gteGFC - GIR2), 0)) >> 12);
	gteMAC3 = BIR3 + ((gteIR0 * limB1(A3U((int64_t)gteBFC - BIR3), 0)) >> 12);

	gteIR1 = limB1(gteMAC1, lm);
	gteIR2 = limB2(gteMAC2, lm);
	gteIR3 = limB3(gteMAC3, lm);

	gteRGB0 = gteRGB1;
	gteRGB1 = gteRGB2;
	gteCODE2 = gteCODE;
	gteR2 = limC1(gteMAC1 >> 4);
	gteG2 = limC2(gteMAC2 >> 4);
	gteB2 = limC3(gteMAC3 >> 4);
}

// NOTE: 'gteop' parameter is instruction opcode shifted right 10 places.
void gteGPF(uint32_t gteop) {
	int shift = 12 * GTE_SF(gteop);

#ifdef GTE_LOG
	GTE_LOG("GTE GPF\n");
#endif
	psxRegs.cycle += 5;
	gteFLAG = 0;

	gteMAC1 = (gteIR0 * gteIR1) >> shift;
	gteMAC2 = (gteIR0 * gteIR2) >> shift;
	gteMAC3 = (gteIR0 * gteIR3) >> shift;
	gteIR1 = limB1(gteMAC1, 0);
	gteIR2 = limB2(gteMAC2, 0);
	gteIR3 = limB3(gteMAC3, 0);

	gteRGB0 = gteRGB1;
	gteRGB1 = gteRGB2;
	gteCODE2 = gteCODE;
	gteR2 = limC1(gteMAC1 >> 4);
	gteG2 = limC2(gteMAC2 >> 4);
	gteB2 = limC3(gteMAC3 >> 4);
}

// NOTE: 'gteop' parameter is instruction opcode shifted right 10 places.
void gteGPL(uint32_t gteop) {
	int shift = 12 * GTE_SF(gteop);

#ifdef GTE_LOG
	GTE_LOG("GTE GPL\n");
#endif
	psxRegs.cycle += 5;
	gteFLAG = 0;

	gteMAC1 = A1((((int64_t)gteMAC1 << shift) + ((int64_t)gteIR0 * gteIR1)) >> shift);
	gteMAC2 = A2((((int64_t)gteMAC2 << shift) + ((int64_t)gteIR0 * gteIR2)) >> shift);
	gteMAC3 = A3((((int64_t)gteMAC3 << shift) + ((int64_t)gteIR0 * gteIR3)) >> shift);
	gteIR1 = limB1(gteMAC1, 0);
	gteIR2 = limB2(gteMAC2, 0);
	gteIR3 = limB3(gteMAC3, 0);

	gteRGB0 = gteRGB1;
	gteRGB1 = gteRGB2;
	gteCODE2 = gteCODE;
	gteR2 = limC1(gteMAC1 >> 4);
	gteG2 = limC2(gteMAC2 >> 4);
	gteB2 = limC3(gteMAC3 >> 4);
}

// NOTE: 'gteop' parameter is instruction opcode shifted right 10 places.
void gteDPCS(uint32_t gteop) {
	int shift = 12 * GTE_SF(gteop);

#ifdef GTE_LOG
	GTE_LOG("GTE DPCS\n");
#endif
	psxRegs.cycle += 8;
	gteFLAG = 0;

	gteMAC1 = ((gteR << 16) + (gteIR0 * limB1(A1U(((int64_t)gteRFC - (gteR << 4)) << (12 - shift)), 0))) >> 12;
	gteMAC2 = ((gteG << 16) + (gteIR0 * limB2(A2U(((int64_t)gteGFC - (gteG << 4)) << (12 - shift)), 0))) >> 12;
	gteMAC3 = ((gteB << 16) + (gteIR0 * limB3(A3U(((int64_t)gteBFC - (gteB << 4)) << (12 - shift)), 0))) >> 12;

	gteIR1 = limB1(gteMAC1, 0);
	gteIR2 = limB2(gteMAC2, 0);
	gteIR3 = limB3(gteMAC3, 0);
	gteRGB0 = gteRGB1;
	gteRGB1 = gteRGB2;
	gteCODE2 = gteCODE;
	gteR2 = limC1(gteMAC1 >> 4);
	gteG2 = limC2(gteMAC2 >> 4);
	gteB2 = limC3(gteMAC3 >> 4);
}

void gteDPCT(void) {
	int v;

#ifdef GTE_LOG
	GTE_LOG("GTE DPCT\n");
#endif
	psxRegs.cycle += 17;
	gteFLAG = 0;

	for (v = 0; v < 3; v++) {
		gteMAC1 = ((gteR0 << 16) + (gteIR0 * limB1(A1U((int64_t)gteRFC - (gteR0 << 4)), 0))) >> 12;
		gteMAC2 = ((gteG0 << 16) + (gteIR0 * limB1(A2U((int64_t)gteGFC - (gteG0 << 4)), 0))) >> 12;
		gteMAC3 = ((gteB0 << 16) + (gteIR0 * limB1(A3U((int64_t)gteBFC - (gteB0 << 4)), 0))) >> 12;

		gteRGB0 = gteRGB1;
		gteRGB1 = gteRGB2;
		gteCODE2 = gteCODE;
		gteR2 = limC1(gteMAC1 >> 4);
		gteG2 = limC2(gteMAC2 >> 4);
		gteB2 = limC3(gteMAC3 >> 4);
	}
	gteIR1 = limB1(gteMAC1, 0);
	gteIR2 = limB2(gteMAC2, 0);
	gteIR3 = limB3(gteMAC3, 0);
}

void gteNCS(void) {
#ifdef GTE_LOG
	GTE_LOG("GTE NCS\n");
#endif
	psxRegs.cycle += 14;
	gteFLAG = 0;

	gteMAC1 = ((int64_t)(gteL11 * gteVX0) + (gteL12 * gteVY0) + (gteL13 * gteVZ0)) >> 12;
	gteMAC2 = ((int64_t)(gteL21 * gteVX0) + (gteL22 * gteVY0) + (gteL23 * gteVZ0)) >> 12;
	gteMAC3 = ((int64_t)(gteL31 * gteVX0) + (gteL32 * gteVY0) + (gteL33 * gteVZ0)) >> 12;
	gteIR1 = limB1(gteMAC1, 1);
	gteIR2 = limB2(gteMAC2, 1);
	gteIR3 = limB3(gteMAC3, 1);
	gteMAC1 = A1((((int64_t)gteRBK << 12) + (gteLR1 * gteIR1) + (gteLR2 * gteIR2) + (gteLR3 * gteIR3)) >> 12);
	gteMAC2 = A2((((int64_t)gteGBK << 12) + (gteLG1 * gteIR1) + (gteLG2 * gteIR2) + (gteLG3 * gteIR3)) >> 12);
	gteMAC3 = A3((((int64_t)gteBBK << 12) + (gteLB1 * gteIR1) + (gteLB2 * gteIR2) + (gteLB3 * gteIR3)) >> 12);
	gteIR1 = limB1(gteMAC1, 1);
	gteIR2 = limB2(gteMAC2, 1);
	gteIR3 = limB3(gteMAC3, 1);

	gteRGB0 = gteRGB1;
	gteRGB1 = gteRGB2;
	gteCODE2 = gteCODE;
	gteR2 = limC1(gteMAC1 >> 4);
	gteG2 = limC2(gteMAC2 >> 4);
	gteB2 = limC3(gteMAC3 >> 4);
}

void gteNCT(void) {
	int v;
	int32_t vx, vy, vz;

#ifdef GTE_LOG
	GTE_LOG("GTE NCT\n");
#endif
	psxRegs.cycle += 30;
	gteFLAG = 0;

	for (v = 0; v < 3; v++) {
		vx = VX(v);
		vy = VY(v);
		vz = VZ(v);
		gteMAC1 = ((int64_t)(gteL11 * vx) + (gteL12 * vy) + (gteL13 * vz)) >> 12;
		gteMAC2 = ((int64_t)(gteL21 * vx) + (gteL22 * vy) + (gteL23 * vz)) >> 12;
		gteMAC3 = ((int64_t)(gteL31 * vx) + (gteL32 * vy) + (gteL33 * vz)) >> 12;
		gteIR1 = limB1(gteMAC1, 1);
		gteIR2 = limB2(gteMAC2, 1);
		gteIR3 = limB3(gteMAC3, 1);
		gteMAC1 = A1((((int64_t)gteRBK << 12) + (gteLR1 * gteIR1) + (gteLR2 * gteIR2) + (gteLR3 * gteIR3)) >> 12);
		gteMAC2 = A2((((int64_t)gteGBK << 12) + (gteLG1 * gteIR1) + (gteLG2 * gteIR2) + (gteLG3 * gteIR3)) >> 12);
		gteMAC3 = A3((((int64_t)gteBBK << 12) + (gteLB1 * gteIR1) + (gteLB2 * gteIR2) + (gteLB3 * gteIR3)) >> 12);
		gteRGB0 = gteRGB1;
		gteRGB1 = gteRGB2;
		gteCODE2 = gteCODE;
		gteR2 = limC1(gteMAC1 >> 4);
		gteG2 = limC2(gteMAC2 >> 4);
		gteB2 = limC3(gteMAC3 >> 4);
	}
	gteIR1 = limB1(gteMAC1, 1);
	gteIR2 = limB2(gteMAC2, 1);
	gteIR3 = limB3(gteMAC3, 1);
}

void gteCC(void) {
#ifdef GTE_LOG
	GTE_LOG("GTE CC\n");
#endif
	psxRegs.cycle += 11;
	gteFLAG = 0;

	gteMAC1 = A1((((int64_t)gteRBK << 12) + (gteLR1 * gteIR1) + (gteLR2 * gteIR2) + (gteLR3 * gteIR3)) >> 12);
	gteMAC2 = A2((((int64_t)gteGBK << 12) + (gteLG1 * gteIR1) + (gteLG2 * gteIR2) + (gteLG3 * gteIR3)) >> 12);
	gteMAC3 = A3((((int64_t)gteBBK << 12) + (gteLB1 * gteIR1) + (gteLB2 * gteIR2) + (gteLB3 * gteIR3)) >> 12);
	gteIR1 = limB1(gteMAC1, 1);
	gteIR2 = limB2(gteMAC2, 1);
	gteIR3 = limB3(gteMAC3, 1);
	gteMAC1 = ((int32_t)gteR * gteIR1) >> 8;
	gteMAC2 = ((int32_t)gteG * gteIR2) >> 8;
	gteMAC3 = ((int32_t)gteB * gteIR3) >> 8;
	gteIR1 = limB1(gteMAC1, 1);
	gteIR2 = limB2(gteMAC2, 1);
	gteIR3 = limB3(gteMAC3, 1);

	gteRGB0 = gteRGB1;
	gteRGB1 = gteRGB2;
	gteCODE2 = gteCODE;
	gteR2 = limC1(gteMAC1 >> 4);
	gteG2 = limC2(gteMAC2 >> 4);
	gteB2 = limC3(gteMAC3 >> 4);
}

// NOTE: 'gteop' parameter is instruction opcode shifted right 10 places.
void gteINTPL(uint32_t gteop) {
	int shift = 12 * GTE_SF(gteop);
	int lm = GTE_LM(gteop);

#ifdef GTE_LOG
	GTE_LOG("GTE INTPL\n");
#endif
	psxRegs.cycle += 8;
	gteFLAG = 0;

	gteMAC1 = ((gteIR1 << 12) + (gteIR0 * limB1(A1U((int64_t)gteRFC - gteIR1), 0))) >> shift;
	gteMAC2 = ((gteIR2 << 12) + (gteIR0 * limB2(A2U((int64_t)gteGFC - gteIR2), 0))) >> shift;
	gteMAC3 = ((gteIR3 << 12) + (gteIR0 * limB3(A3U((int64_t)gteBFC - gteIR3), 0))) >> shift;
	gteIR1 = limB1(gteMAC1, lm);
	gteIR2 = limB2(gteMAC2, lm);
	gteIR3 = limB3(gteMAC3, lm);
	gteRGB0 = gteRGB1;
	gteRGB1 = gteRGB2;
	gteCODE2 = gteCODE;
	gteR2 = limC1(gteMAC1 >> 4);
	gteG2 = limC2(gteMAC2 >> 4);
	gteB2 = limC3(gteMAC3 >> 4);
}

void gteCDP(void) {
#ifdef GTE_LOG
	GTE_LOG("GTE CDP\n");
#endif
	psxRegs.cycle += 13;
	gteFLAG = 0;

	gteMAC1 = A1((((int64_t)gteRBK << 12) + (gteLR1 * gteIR1) + (gteLR2 * gteIR2) + (gteLR3 * gteIR3)) >> 12);
	gteMAC2 = A2((((int64_t)gteGBK << 12) + (gteLG1 * gteIR1) + (gteLG2 * gteIR2) + (gteLG3 * gteIR3)) >> 12);
	gteMAC3 = A3((((int64_t)gteBBK << 12) + (gteLB1 * gteIR1) + (gteLB2 * gteIR2) + (gteLB3 * gteIR3)) >> 12);
	gteIR1 = limB1(gteMAC1, 1);
	gteIR2 = limB2(gteMAC2, 1);
	gteIR3 = limB3(gteMAC3, 1);
	gteMAC1 = (((gteR << 4) * gteIR1) + (gteIR0 * limB1(A1U((int64_t)gteRFC - ((gteR * gteIR1) >> 8)), 0))) >> 12;
	gteMAC2 = (((gteG << 4) * gteIR2) + (gteIR0 * limB2(A2U((int64_t)gteGFC - ((gteG * gteIR2) >> 8)), 0))) >> 12;
	gteMAC3 = (((gteB << 4) * gteIR3) + (gteIR0 * limB3(A3U((int64_t)gteBFC - ((gteB * gteIR3) >> 8)), 0))) >> 12;
	gteIR1 = limB1(gteMAC1, 1);
	gteIR2 = limB2(gteMAC2, 1);
	gteIR3 = limB3(gteMAC3, 1);

	gteRGB0 = gteRGB1;
	gteRGB1 = gteRGB2;
	gteCODE2 = gteCODE;
	gteR2 = limC1(gteMAC1 >> 4);
	gteG2 = limC2(gteMAC2 >> 4);
	gteB2 = limC3(gteMAC3 >> 4);
}

#ifdef X7_GTE_SELFTEST
/* X7 Game, test builds only (-DX7_GTE_SELFTEST): every RTPS and RTPT runs
 * the original and the fast function on the same registers and compares all
 * of CP2 and the cycle count; a difference prints the inputs and aborts.
 * X7_GTE_FUZZ=N in the environment first does N random calls (typical
 * values, full-range values, and values right at the limits).
 * x7_gte_stats: RTPS calls, of them with FLAG 0, RTPT calls, with FLAG 0,
 * MVMVA calls, with FLAG 0. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

unsigned long long x7_gte_stats[6];

static void gte_dump(const char *what, const psxCP2Data *d, const psxCP2Ctrl *c)
{
	int i;

	fprintf(stderr, "%s\n data:", what);
	for (i = 0; i < 32; i++)
		fprintf(stderr, " %08x", (unsigned)d->r[i]);
	fprintf(stderr, "\n ctrl:");
	for (i = 0; i < 32; i++)
		fprintf(stderr, " %08x", (unsigned)c->r[i]);
	fprintf(stderr, "\n");
}

static void gte_selftest_call(int rtpt)
{
	psxCP2Data d_in = psxRegs.CP2D, d_ref;
	psxCP2Ctrl c_in = psxRegs.CP2C, c_ref;
	const uint32_t cyc_in = psxRegs.cycle;
	uint32_t cyc_ref;

	if (rtpt) gteRTPT_ref(); else gteRTPS_ref();
	d_ref = psxRegs.CP2D;
	c_ref = psxRegs.CP2C;
	cyc_ref = psxRegs.cycle;

	psxRegs.CP2D = d_in;
	psxRegs.CP2C = c_in;
	psxRegs.cycle = cyc_in;
	if (rtpt) gteRTPT_fast(); else gteRTPS_fast();
	x7_gte_stats[rtpt * 2]++;
	if (!gteFLAG)
		x7_gte_stats[rtpt * 2 + 1]++;
	if (memcmp(&psxRegs.CP2D, &d_ref, sizeof(d_ref)) || memcmp(&psxRegs.CP2C, &c_ref, sizeof(c_ref)) ||
	    psxRegs.cycle != cyc_ref) {
		gte_dump(rtpt ? "GTE selftest: RTPT differs; inputs:" : "GTE selftest: RTPS differs; inputs:", &d_in, &c_in);
		gte_dump("original:", &d_ref, &c_ref);
		gte_dump("new:", &psxRegs.CP2D, &psxRegs.CP2C);
		abort();
	}
}

static void gte_selftest_mvmva(uint32_t gteop)
{
	psxCP2Data d_in = psxRegs.CP2D, d_ref;
	psxCP2Ctrl c_in = psxRegs.CP2C, c_ref;
	const uint32_t cyc_in = psxRegs.cycle;
	uint32_t cyc_ref;

	gteMVMVA_ref(gteop);
	d_ref = psxRegs.CP2D;
	c_ref = psxRegs.CP2C;
	cyc_ref = psxRegs.cycle;

	psxRegs.CP2D = d_in;
	psxRegs.CP2C = c_in;
	psxRegs.cycle = cyc_in;
	gteMVMVA_fast(gteop);
	x7_gte_stats[4]++;
	if (!gteFLAG)
		x7_gte_stats[5]++;
	if (memcmp(&psxRegs.CP2D, &d_ref, sizeof(d_ref)) || memcmp(&psxRegs.CP2C, &c_ref, sizeof(c_ref)) ||
	    psxRegs.cycle != cyc_ref) {
		fprintf(stderr, "GTE selftest: MVMVA op %03x differs\n", (unsigned)gteop);
		gte_dump("inputs:", &d_in, &c_in);
		gte_dump("original:", &d_ref, &c_ref);
		gte_dump("new:", &psxRegs.CP2D, &psxRegs.CP2C);
		abort();
	}
}

static uint32_t fz_s = 0x2545f491;
static uint32_t fz(void)
{
	fz_s ^= fz_s << 13; fz_s ^= fz_s >> 17; fz_s ^= fz_s << 5;
	return fz_s;
}
/* a 16-bit value: small, full range, or right at a limit */
static int32_t fz16(void)
{
	static const int16_t edge[] = { 0, 1, -1, 0x7fff, -0x8000, 0x7ffe, -0x7fff, 0x1000, -0x1000, 0x400, -0x400, 0x3ff, -0x401 };
	const uint32_t r = fz();

	switch (r & 7) {
	case 0: case 1: case 2: return (int16_t)(fz() % 8193) - 4096;
	case 3: case 4: return (int16_t)fz();
	case 5: return edge[fz() % (sizeof(edge) / sizeof(edge[0]))] + (int32_t)(fz() % 5) - 2;
	default: return (int16_t)(fz() % 513) - 256;
	}
}
static int32_t fz32(void)
{
	const uint32_t r = fz();

	switch (r & 7) {
	case 0: return (int32_t)fz();
	case 1: return (int32_t)(0x7fffffffu - fz() % 70000);
	case 2: return (int32_t)(0x80000000u + fz() % 70000);
	case 3: return (int32_t)(fz() % 0x2000001) - 0x1000000;
	default: return (int32_t)(fz() % 0x20001) - 0x10000;
	}
}

static void __attribute__((constructor)) gte_fuzz(void)
{
	const char *e = getenv("X7_GTE_FUZZ");
	unsigned long n = e ? strtoul(e, NULL, 0) : 0, i;
	int k;

	if (!n)
		return;
	for (i = 0; i < n; i++) {
		const uint32_t mode = fz() % 20;

		for (k = 0; k < 32; k++) {
			psxRegs.CP2D.r[k] = fz();
			psxRegs.CP2C.r[k] = fz();
		}
		if (mode >= 10) {
			/* what a game sends: a rotation, vertices in front of the
			 * camera and mostly on screen, so that the fast path is
			 * taken; the results still straddle every limit */
			static const int16_t cs[][2] = { {4096, 0}, {3547, 2048}, {2896, 2896}, {2048, 3547}, {0, 4096}, {-2896, 2896}, {4096, 64}, {3000, -2800} };
			const int16_t c = cs[fz() % 8][0], sn = cs[fz() % 8][1];
			const uint32_t hh = 0x80 + fz() % 0x380;

			for (k = 0; k < 3; k++) {
				psxRegs.CP2D.p[k << 1].sw.l = (int32_t)(fz() % 1201) - 600;
				psxRegs.CP2D.p[k << 1].sw.h = (int32_t)(fz() % 1201) - 600;
				psxRegs.CP2D.p[(k << 1) + 1].sw.l = (int32_t)(fz() % 1201) - 600;
			}
			switch (mode % 3) {
			case 0: gteR11 = c; gteR12 = -sn; gteR13 = 0; gteR21 = sn; gteR22 = c; gteR23 = 0; gteR31 = 0; gteR32 = 0; gteR33 = 4096; break;
			case 1: gteR11 = c; gteR12 = 0; gteR13 = sn; gteR21 = 0; gteR22 = 4096; gteR23 = 0; gteR31 = -sn; gteR32 = 0; gteR33 = c; break;
			default: gteR11 = 4096; gteR12 = 0; gteR13 = 0; gteR21 = 0; gteR22 = c; gteR23 = -sn; gteR31 = 0; gteR32 = sn; gteR33 = c; break;
			}
			gteTRX = (int32_t)(fz() % 4001) - 2000;
			gteTRY = (int32_t)(fz() % 4001) - 2000;
			/* depth: anywhere, or right at H / 2 (the divide's limit),
			 * or right at the top of the range */
			switch (fz() % 8) {
			case 0: gteTRZ = (int32_t)(hh / 2) + (int32_t)(fz() % 1300) - 650; break;
			case 1: gteTRZ = 0x7fff - (int32_t)(fz() % 1300); break;
			default: gteTRZ = 700 + (int32_t)(fz() % 30000); break;
			}
			gteOFX = (int32_t)((fz() % 513) << 16) + (int32_t)(fz() & 0xffff);
			gteOFY = (int32_t)((fz() % 241) << 16) + (int32_t)(fz() & 0xffff);
			gteH = hh;
			gteDQA = (int32_t)(fz() % 0x801) - 0x400;
			gteDQB = (int32_t)(fz() % 0x1400000) - 0x200000;
			psxRegs.cycle = fz();
			if (i % 3 == 2) {
				/* the light and colour matrices and their vectors too */
				for (k = 8; k < 24; k++)
					if ((k & 7) < 5)
						psxRegs.CP2C.r[k] = (uint32_t)(uint16_t)fz16() | ((uint32_t)(uint16_t)fz16() << 16);
					else
						psxRegs.CP2C.r[k] = (uint32_t)fz32();
				psxRegs.CP2D.p[9].sw.l = fz16(); psxRegs.CP2D.p[10].sw.l = fz16(); psxRegs.CP2D.p[11].sw.l = fz16();
				gte_selftest_mvmva(fz() & 0x3ff);
			} else
				gte_selftest_call(i & 1);
			continue;
		}
		/* the vectors, the rotation matrix, the translation */
		for (k = 0; k < 3; k++) {
			psxRegs.CP2D.p[k << 1].sw.l = fz16();
			psxRegs.CP2D.p[k << 1].sw.h = fz16();
			psxRegs.CP2D.p[(k << 1) + 1].sw.l = fz16();
		}
		if (mode < 6) {
			/* close to a rotation: results land near the limits when
			 * the translation does */
			gteR11 = 4096; gteR12 = 0; gteR13 = 0;
			gteR21 = 0; gteR22 = 4096; gteR23 = 0;
			gteR31 = 0; gteR32 = 0; gteR33 = 4096;
			if (mode >= 3) {
				gteR12 = fz16() >> 4; gteR13 = fz16() >> 4; gteR21 = fz16() >> 4;
				gteR23 = fz16() >> 4; gteR31 = fz16() >> 4; gteR32 = fz16() >> 4;
			}
		} else {
			gteR11 = fz16(); gteR12 = fz16(); gteR13 = fz16();
			gteR21 = fz16(); gteR22 = fz16(); gteR23 = fz16();
			gteR31 = fz16(); gteR32 = fz16(); gteR33 = fz16();
		}
		gteTRX = (mode & 1) ? fz16() : fz32();
		gteTRY = (mode & 1) ? fz16() : fz32();
		gteTRZ = (mode < 8) ? (int32_t)(fz() % 0x9000) - 0x400 + ((fz() & 3) ? 0 : fz16()) : fz32();
		gteOFX = (mode & 2) ? (int32_t)((fz() % 641) << 16) : fz32();
		gteOFY = (mode & 2) ? (int32_t)((fz() % 481) << 16) : fz32();
		gteH = (mode < 7) ? fz() % 0x800 : fz() & 0xffff;
		gteDQA = fz16();
		gteDQB = (mode & 4) ? (int32_t)(fz() % 0x2000000) : fz32();
		psxRegs.cycle = fz();
		if (i % 3 == 2)
			gte_selftest_mvmva(fz() & 0x3ff);
		else
			gte_selftest_call(i & 1);
	}
	fprintf(stderr, "GTE fuzz: %lu calls, without a flag: RTPS %llu of %llu, RTPT %llu of %llu, MVMVA %llu of %llu; no difference\n",
		n, x7_gte_stats[1], x7_gte_stats[0], x7_gte_stats[3], x7_gte_stats[2], x7_gte_stats[5], x7_gte_stats[4]);
	memset(&psxRegs.CP2D, 0, sizeof(psxRegs.CP2D));
	memset(&psxRegs.CP2C, 0, sizeof(psxRegs.CP2C));
	psxRegs.cycle = 0;
	memset(x7_gte_stats, 0, sizeof(x7_gte_stats));
	if (getenv("X7_GTE_FUZZ_ONLY"))
		exit(0);
}
#endif /* X7_GTE_SELFTEST */
