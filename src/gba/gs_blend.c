/* Native fast path for Golden Sun's battle effect compositing loops.
 *
 * Psynergy and attack effects are drawn by ARM routines the game loads into
 * IWRAM with each effect overlay (at a different address in each overlay).
 * Two of them were most of the interpreted work in console battle reports:
 * they composite an 8bpp bitmap into a 128-pixel-wide canvas of 8x8 tiles,
 * row by row (lead pixels up to a tile edge, 8-pixel tile rows, tail pixels),
 *   F1: dst = max(dst, src)            (byte compare, conditional store)
 *   F2: dst = min(dst + src, 63)       (word-wise add, saturated via 0x40404040)
 *
 * Both share one row loop shape (offsets from the row start R, the
 * "and ip, r3, #56"): lead loop R+0x1C, tile-row loop R+0x40 (F1) / R+0x48
 * (F2), tail loop, row end R+0xF0, "pop" at R+0x100. The hook triggers at R
 * and at the tile-row loop head, recognised by the instruction there and the
 * whole loop's code (its signature, gsBlendSigs), wherever the overlay put it.
 *
 * The loops run natively unit by unit (row start, one lead/tail pixel, one
 * tile row, row end), with the interpreter's exact registers, flags, memory
 * access order and cycle counts. A unit only runs when even its worst case
 * ends before the next scheduled event, so every instruction starts at the
 * same emulated time as when interpreted and events/IRQs land exactly where
 * they would; otherwise the interpreter takes the next instructions.
 */
#include "gs_native.h"

#include <mgba-util/math.h>

#include <stdio.h>
#include <string.h>

#include "gs_sig.h"

#define GS_BLEND_ROW_OP 0xE203C038u // and ip, r3, #56
#define GS_BLEND_CODE_WORDS 65
// The canvas's width is in a row's second and third instructions (and lr, r3,
// #lines; orr ip, ip, lr, lsl #n): 128 texels as below in the signatures, 64
// and 256 in some of The Lost Age's effects. Those of the copy last matched.
#define GS_BLEND_LINE_W1 0xE203ED0Fu
#define GS_BLEND_LINE_W2 0xE18CC20Eu
static uint32_t gsBlendLineMask = 0x3C0;
static int gsBlendLineShift = 4;

// The copies' code by signature (gs_sig.h), [kind][forward, mirrored]: words
// and signature. Mirrored copies (an effect drawn flipped) read the source
// backwards: "ldrb r5, [r1], #-1" and "sub ip, r1, ..." instead of #1 and add.
struct GsBlendSig {
	int words;
	uint32_t sig;
};
static const struct GsBlendSig gsBlendSigs[4][2] = {
	{ { 65, 0x67B7A2CAu }, { 65, 0x2067840Au } }, // Max
	{ { 65, 0x144B3BFDu }, { 65, 0x53C77AEDu } }, // Add
	{ { 70, 0xF418E568u }, { 70, 0xF50BB77Bu } }, // MaxW
	{ { 58, 0xE64BB6DAu }, { 58, 0xEC89D18Au } }, // Key
};
// The single instructions that tell the copies apart at a row entry.
#define GS_BLEND_MAXW_W4 0xE1A0E00Bu
#define GS_BLEND_KEY_W8 0xE3550000u
#define GS_BLEND_MAX_W5 0x0A000007u


/* A third compile of F1 (Hydros Statue's Tundra / Mia's Hielo overlay, base
 * 0x030063F4): a tile countdown in lr (mov lr, fp after the row setup) and,
 * after the lead loop and after each tile, "subs lr, lr, #1; subeq r9, r9,
 * #0x400": a canvas row of fp tiles that wraps. 70 words, units shifted
 * (gsBlendUnitPc[GS_BLEND_MAXW]); single steps go through _genStep.
 */
#define GS_BLEND_MAXW_WORDS 70

/* F3, a transparent copy (the same boss's overlay, base 0x030065A8):
 * dst = src where src != 0, "ldrb r5, [r1], #1; cmp r5, #0; strbne r5,
 * [r9, #k]", the tile row's 8 pixels with no load of the destination, r9
 * moved on by 8 after them. 58 words.
 */
#define GS_BLEND_KEY_WORDS 58

enum GsBlendKind {
	GS_BLEND_MAX,
	GS_BLEND_ADD,
	GS_BLEND_MAXW,
	GS_BLEND_KEY,
};
#define GS_BLEND_KINDS 4
// Template words per kind (the last is the pop, the copy's exit).
static const int gsBlendWords[GS_BLEND_KINDS] = { GS_BLEND_CODE_WORDS, GS_BLEND_CODE_WORDS, GS_BLEND_MAXW_WORDS,
	                                              GS_BLEND_KEY_WORDS };
#define GS_BLEND_IDX_MAX GS_BLEND_MAXW_WORDS

#define GS_BLEND_LDRB_SRC 0xE4D15001u
#define GS_BLEND_LDRB_SRC_BACK 0xE4515001u

enum GsBlendUnit {
	GS_UNIT_ROW,
	GS_UNIT_LEAD,
	GS_UNIT_WORDS,
	GS_UNIT_TILE_ROW,
	GS_UNIT_TAIL_START,
	GS_UNIT_TAIL,
	GS_UNIT_ROW_END,
	GS_UNIT_EXIT,
	// The second 4 pixels of a tile row (TILE_ROW is the first 4): events
	// come every few hundred cycles in battle, and a whole tile row often
	// didn't fit before the next one.
	GS_UNIT_TILE_HALF,
};

// Unit start offsets from R: [kind][unit].
static const uint16_t gsBlendUnitPc[GS_BLEND_KINDS][9] = {
	{ 0x00, 0x1C, 0x38, 0x40, 0xCC, 0xD8, 0xF0, 0x100, 0x80 },
	{ 0x00, 0x1C, 0x40, 0x48, 0xC4, 0xD0, 0xF0, 0x100, 0x80 },
	{ 0x00, 0x20, 0x44, 0x4C, 0xE0, 0xEC, 0x104, 0x114, 0x8C },
	{ 0x00, 0x1C, 0x38, 0x40, 0xB0, 0xBC, 0xD4, 0xE4, 0x70 },
};

// A copy's signature (forward or mirrored).
static const struct GsBlendSig* _kindCode(enum GsBlendKind kind, bool back) {
	return &gsBlendSigs[kind][back ? 1 : 0];
}

#ifdef GS_NO_BLEND_HLE
bool gsHleBlendEnabled = false;
#else
bool gsHleBlendEnabled = true;
#endif
// The transparent-copy kind (GS_BLEND_KEY): off, those copies go to
// gsTryKeyCopyJump and the interpreter as before (video.c keyab.on).
bool gsBlendKeyEnabled = true;
// Units run natively / hook entries that ran at least one (whole session).
unsigned gsBlendUnits = 0;
unsigned gsBlendEntries = 0;
#if defined(GS_PERF_LOG) || defined(GS_DIAGNOSTICS)
// Why a run stopped before the copy's end, per unit (perf_det `bstop`).
unsigned gsBlendStopFit[9];
unsigned gsBlendStopRam[9];
uint32_t gsBlendRamR1, gsBlendRamR9;
#endif
// Single instructions run (see _stepAdd) and generic ones (_genStep),
// whole session.
unsigned gsBlendSteps = 0;
unsigned gsBlendGenericSteps = 0;

// Worst-case cycles of the unit, for the next-event check.
static int32_t _unitMax(struct GsNative* b, enum GsBlendKind kind, enum GsBlendUnit unit) {
	int32_t p = b->p;
	int32_t l8 = p + b->ns + 2 + b->ew16;
	int32_t s8 = p + b->ns + 1 + b->ew16;
	int32_t l32 = p + b->ns + 2 + b->ew32;
	int32_t s32 = p + b->ns + 1 + b->ew32;
	int32_t br = p + b->branch;
	// MAXW: mov lr, fp in the row setup; subs lr and subeq r9 after the
	// lead loop and each tile.
	int32_t w = kind == GS_BLEND_MAXW ? 2 * p : 0;
	switch (unit) {
	case GS_UNIT_ROW:
		return 6 * p + br + w / 2;
	case GS_UNIT_LEAD:
	case GS_UNIT_TAIL:
		if (kind == GS_BLEND_KEY) {
			// ldrb; cmp #0; strbne; add r9, #1; cmp r1, ip; bne (+ add r9, #56)
			return l8 + s8 + 3 * p + br + p;
		}
		if (kind != GS_BLEND_ADD) {
			return 2 * l8 + 2 * p + s8 + br + p + w;
		}
		return 2 * l8 + 4 * p + s8 + br + p;
	case GS_UNIT_WORDS:
	case GS_UNIT_TAIL_START:
		return 2 * p + br;
	case GS_UNIT_TILE_ROW:
		if (kind == GS_BLEND_KEY) {
			return 4 * l8 + 4 * s8 + 4 * p;
		}
		if (kind != GS_BLEND_ADD) {
			return 4 * l8 + l32 + 4 * s8 + 7 * p;
		}
		return 4 * l8 + l32 + s32 + 8 * p;
	case GS_UNIT_TILE_HALF:
		// ... and add r9, r9, #56; subs ip, ip, #1; bne
		if (kind == GS_BLEND_KEY) {
			// ... add r9, #8; add r9, #56; subs ip, ip, #1; bne
			return 4 * l8 + 4 * s8 + 7 * p + br;
		}
		if (kind != GS_BLEND_ADD) {
			return 4 * l8 + l32 + 4 * s8 + 9 * p + br + w;
		}
		return 4 * l8 + l32 + s32 + 10 * p + br;
	case GS_UNIT_ROW_END:
		return 3 * p + br;
	default:
		return 0x7FFFFFFF;
	}
}

// Every address the unit touches is EWRAM/IWRAM (anything else -- I/O,
// VRAM -- is left to the interpreter).
static bool _unitRam(struct GsNative* b, enum GsBlendUnit unit, bool back) {
	uint32_t* r = b->r;
	switch (unit) {
	case GS_UNIT_LEAD:
	case GS_UNIT_TAIL:
		return gsnRam(r[1]) && gsnRam(r[9]);
	case GS_UNIT_TILE_ROW:
	case GS_UNIT_TILE_HALF:
		return gsnRam(r[1]) && gsnRam(back ? r[1] - 3 : r[1] + 3) && gsnRam(r[9]) && gsnRam(r[9] + 7);
	default:
		return true;
	}
}

static enum GsBlendUnit _runUnit(struct GsNative* b, enum GsBlendKind kind, enum GsBlendUnit unit, bool back) {
	uint32_t* r = b->r;
	int32_t p = b->p;
	// Source step: +1, or -1 in the mirrored copies.
	uint32_t step = back ? (uint32_t) -1 : 1;
	switch (unit) {
	case GS_UNIT_ROW:
		// and ip, r3, #56; and lr, r3, #0x3C0; orr ip, ip, lr, lsl #4;
		// add r9, r0, ip; cmp r7, #0; beq words; add ip, r1, r7
		r[14] = r[3] & gsBlendLineMask;
		r[12] = (r[3] & 56) | (r[14] << gsBlendLineShift);
		r[9] = r[0] + r[12];
		if (kind == GS_BLEND_MAXW) {
			// mov lr, fp: the row's tile countdown
			r[14] = r[11];
			b->cycles += p;
		}
		gsnSubs(b, r[7], 0);
		b->cycles += 5 * p;
		gsnBranch(b, b->z);
		if (b->z) {
			return GS_UNIT_WORDS;
		}
		r[12] = back ? r[1] - r[7] : r[1] + r[7];
		b->cycles += p;
		return GS_UNIT_LEAD;

	case GS_UNIT_LEAD:
	case GS_UNIT_TAIL:
		if (kind == GS_BLEND_KEY) {
			// ldrb r5, [r1], #1; cmp r5, #0; strbne r5, [r9]; add r9, r9, #1;
			// cmp r1, ip; bne
			r[5] = gsnLoad8(b, r[1]);
			r[1] += step;
			gsnSubs(b, r[5], 0);
			b->cycles += p;
			if (!b->z) {
				gsnStore8(b, r[9], r[5]);
			} else {
				b->cycles += p;
			}
			r[9] += 1;
			gsnSubs(b, r[1], r[12]);
			b->cycles += 2 * p;
			gsnBranch(b, !b->z);
			if (!b->z) {
				return unit;
			}
			if (unit == GS_UNIT_TAIL) {
				return GS_UNIT_ROW_END;
			}
			r[9] += 56;
			b->cycles += p;
			return GS_UNIT_WORDS;
		}
		r[5] = gsnLoad8(b, r[1]);
		r[1] += step;
		r[8] = gsnLoad8(b, r[9]++);
		if (kind != GS_BLEND_ADD) {
			// cmp r5, r8; strbgt r5, [r9, #-1]
			gsnSubs(b, r[5], r[8]);
			b->cycles += p;
			if (gsnGt(b)) {
				gsnStore8(b, r[9] - 1, r[5]);
			} else {
				b->cycles += p;
			}
		} else {
			// add r5, r5, r8; cmp r5, #63; movcs r5, #63; strb r5, [r9, #-1]
			r[5] += r[8];
			gsnSubs(b, r[5], 63);
			if (b->c) {
				r[5] = 63;
			}
			b->cycles += 3 * p;
			gsnStore8(b, r[9] - 1, r[5]);
		}
		// cmp r1, ip; bne
		gsnSubs(b, r[1], r[12]);
		b->cycles += p;
		gsnBranch(b, !b->z);
		if (!b->z) {
			return unit;
		}
		if (unit == GS_UNIT_TAIL) {
			return GS_UNIT_ROW_END;
		}
		// add r9, r9, #56
		r[9] += 56;
		b->cycles += p;
		if (kind == GS_BLEND_MAXW) {
			// subs lr, lr, #1; subeq r9, r9, #0x400
			r[14] = gsnSubs(b, r[14], 1);
			if (b->z) {
				r[9] -= 0x400;
			}
			b->cycles += 2 * p;
		}
		return GS_UNIT_WORDS;

	case GS_UNIT_WORDS:
		// lsrs ip, r4, #3; beq tail
		b->c = (r[4] >> 2) & 1;
		r[12] = r[4] >> 3;
		b->n = false;
		b->z = !r[12];
		b->cycles += p;
		gsnBranch(b, b->z);
		return b->z ? GS_UNIT_TAIL_START : GS_UNIT_TILE_ROW;

	case GS_UNIT_TILE_ROW:
	case GS_UNIT_TILE_HALF: {
		if (kind == GS_BLEND_KEY) {
			// 4x (ldrb r5, [r1], #1; cmp r5, #0; strbne r5, [r9, #k]), k 0-3
			// or 4-7; after the second half add r9, #8; add r9, #56; subs ip;
			// bne
			int k0 = unit == GS_UNIT_TILE_ROW ? 0 : 4;
			int k;
			for (k = k0; k < k0 + 4; ++k) {
				r[5] = gsnLoad8(b, r[1]);
				r[1] += step;
				gsnSubs(b, r[5], 0);
				b->cycles += p;
				if (!b->z) {
					gsnStore8(b, r[9] + k, r[5]);
				} else {
					b->cycles += p;
				}
			}
			if (unit == GS_UNIT_TILE_ROW) {
				return GS_UNIT_TILE_HALF;
			}
			r[9] += 64;
			gsnSubs(b, r[12], 1);
			r[12] -= 1;
			b->cycles += 3 * p;
			gsnBranch(b, !b->z);
			return b->z ? GS_UNIT_TAIL_START : GS_UNIT_TILE_ROW;
		}
		if (kind != GS_BLEND_ADD) {
			// ldrb r5, [r1], #1; ldr r8, [r9], #4; then per byte:
			// (and sl, r8, #mask;) cmp r5, byte; strbgt r5, [r9, #k-4]
			r[5] = gsnLoad8(b, r[1]);
			r[1] += step;
			r[8] = gsnLoad32(b, r[9]);
			r[9] += 4;
			int k;
			for (k = 0; k < 4; ++k) {
				if (k) {
					r[5] = gsnLoad8(b, r[1]);
					r[1] += step;
				}
				uint32_t byte;
				if (k < 3) {
					r[10] = r[8] & (0xFFu << (k * 8));
					byte = r[10] >> (k * 8);
					b->cycles += 2 * p;
				} else {
					byte = r[8] >> 24;
					b->cycles += p;
				}
				gsnSubs(b, r[5], byte);
				if (gsnGt(b)) {
					gsnStore8(b, r[9] - 4 + k, r[5]);
				} else {
					b->cycles += p;
				}
			}
		} else {
			// ldr r8, [r9]; 4x (ldrb r5, [r1], #1; add r8, r8, r5, lsl #8k);
			// and r5, r8, sl; bic r8, r8, sl; sub r5, r5, r5, lsr #6;
			// orr r8, r8, r5; str r8, [r9], #4
			r[8] = gsnLoad32(b, r[9]);
			int k;
			for (k = 0; k < 4; ++k) {
				r[5] = gsnLoad8(b, r[1]);
				r[1] += step;
				r[8] += r[5] << (k * 8);
			}
			r[5] = r[8] & r[10];
			r[8] &= ~r[10];
			r[5] -= r[5] >> 6;
			r[8] |= r[5];
			b->cycles += 8 * p;
			gsnStore32(b, r[9], r[8]);
			r[9] += 4;
		}
		if (unit == GS_UNIT_TILE_ROW) {
			return GS_UNIT_TILE_HALF;
		}
		// add r9, r9, #56; subs ip, ip, #1; bne
		r[9] += 56;
		if (kind == GS_BLEND_MAXW) {
			// subs lr, lr, #1; subeq r9, r9, #0x400 (the canvas row wraps)
			r[14] = gsnSubs(b, r[14], 1);
			if (b->z) {
				r[9] -= 0x400;
			}
			b->cycles += 2 * p;
		}
		gsnSubs(b, r[12], 1);
		r[12] -= 1;
		b->cycles += 2 * p;
		gsnBranch(b, !b->z);
		return b->z ? GS_UNIT_TAIL_START : GS_UNIT_TILE_ROW;
	}

	case GS_UNIT_TAIL_START:
		// ands ip, r4, #7; beq row end; add (sub) ip, r1, ip
		r[12] = r[4] & 7;
		b->n = false;
		b->z = !r[12];
		b->cycles += p;
		gsnBranch(b, b->z);
		if (b->z) {
			return GS_UNIT_ROW_END;
		}
		r[12] = back ? r[1] - r[12] : r[1] + r[12];
		b->cycles += p;
		return GS_UNIT_TAIL;

	case GS_UNIT_ROW_END:
		// add r1, r1, r6; add r3, r3, #8; cmp r3, r2; bne row
		r[1] += r[6];
		r[3] += 8;
		gsnSubs(b, r[3], r[2]);
		b->cycles += 3 * p;
		gsnBranch(b, !b->z);
		return b->z ? GS_UNIT_EXIT : GS_UNIT_ROW;

	default:
		return GS_UNIT_EXIT;
	}
}

/* Single instructions of the copy, by word index from R, for when the next
 * unit doesn't fit before the event: the interpreter's exact work, one
 * instruction at a time, so a run goes on up to the event itself and picks
 * up again right there (gsBlendResumePc) instead of leaving the rest of the
 * unit to the interpreter. Returns false, without running it, when the
 * instruction would touch something other than EWRAM/IWRAM. */
#define GS_BLEND_EXIT_IDX 64

static bool _stepAdd(struct GsNative* b, bool back, int* idx) {
	uint32_t* r = b->r;
	int32_t p = b->p;
	int i = *idx;
	int next = i + 1;
	switch (i) {
	case 0: // and ip, r3, #56
		r[12] = r[3] & 56;
		b->cycles += p;
		break;
	case 1: // and lr, r3, #0x3C0
		r[14] = r[3] & gsBlendLineMask;
		b->cycles += p;
		break;
	case 2: // orr ip, ip, lr, lsl #4
		r[12] |= r[14] << gsBlendLineShift;
		b->cycles += p;
		break;
	case 3: // add r9, r0, ip
		r[9] = r[0] + r[12];
		b->cycles += p;
		break;
	case 4: // cmp r7, #0
		gsnSubs(b, r[7], 0);
		b->cycles += p;
		break;
	case 5: // beq words
		gsnBranch(b, b->z);
		if (b->z) {
			next = 16;
		}
		break;
	case 6: // add (sub) ip, r1, r7
		r[12] = back ? r[1] - r[7] : r[1] + r[7];
		b->cycles += p;
		break;
	case 51: // add (sub) ip, r1, ip
		r[12] = back ? r[1] - r[12] : r[1] + r[12];
		b->cycles += p;
		break;
	case 7: case 52: case 19: case 21: case 23: case 25: case 33: case 35: case 37: case 39:
		// ldrb r5, [r1], #+-1
		if (!gsnRam(r[1])) {
			return false;
		}
		r[5] = gsnLoad8(b, r[1]);
		r[1] += back ? (uint32_t) -1 : 1;
		break;
	case 8: case 53: // ldrb r8, [r9], #1
		if (!gsnRam(r[9])) {
			return false;
		}
		r[8] = gsnLoad8(b, r[9]++);
		break;
	case 9: case 54: // add r5, r5, r8
		r[5] += r[8];
		b->cycles += p;
		break;
	case 10: case 55: // cmp r5, #63
		gsnSubs(b, r[5], 63);
		b->cycles += p;
		break;
	case 11: case 56: // movcs r5, #63
		if (b->c) {
			r[5] = 63;
		}
		b->cycles += p;
		break;
	case 12: case 57: // strb r5, [r9, #-1]
		if (!gsnRam(r[9] - 1)) {
			return false;
		}
		gsnStore8(b, r[9] - 1, r[5]);
		break;
	case 13: case 58: // cmp r1, ip
		gsnSubs(b, r[1], r[12]);
		b->cycles += p;
		break;
	case 14: case 59: // bne pixel loop head
		gsnBranch(b, !b->z);
		if (!b->z) {
			next = i - 7;
		}
		break;
	case 15: case 46: // add r9, r9, #56
		r[9] += 56;
		b->cycles += p;
		break;
	case 16: // lsrs ip, r4, #3
		b->c = (r[4] >> 2) & 1;
		r[12] = r[4] >> 3;
		b->n = false;
		b->z = !r[12];
		b->cycles += p;
		break;
	case 17: // beq tail start
		gsnBranch(b, b->z);
		if (b->z) {
			next = 49;
		}
		break;
	case 18: case 32: // ldr r8, [r9]
		if (!gsnRam(r[9])) {
			return false;
		}
		r[8] = gsnLoad32(b, r[9]);
		break;
	case 20: case 34: // add r8, r8, r5
	case 22: case 36: // add r8, r8, r5, lsl #8
	case 24: case 38: // add r8, r8, r5, lsl #16
	case 26: case 40: // add r8, r8, r5, lsl #24
		r[8] += r[5] << (((i - 20) % 14) * 4);
		b->cycles += p;
		break;
	case 27: case 41: // and r5, r8, sl
		r[5] = r[8] & r[10];
		b->cycles += p;
		break;
	case 28: case 42: // bic r8, r8, sl
		r[8] &= ~r[10];
		b->cycles += p;
		break;
	case 29: case 43: // sub r5, r5, r5, lsr #6
		r[5] -= r[5] >> 6;
		b->cycles += p;
		break;
	case 30: case 44: // orr r8, r8, r5
		r[8] |= r[5];
		b->cycles += p;
		break;
	case 31: case 45: // str r8, [r9], #4
		if (!gsnRam(r[9])) {
			return false;
		}
		gsnStore32(b, r[9], r[8]);
		r[9] += 4;
		break;
	case 47: // subs ip, ip, #1
		gsnSubs(b, r[12], 1);
		r[12] -= 1;
		b->cycles += p;
		break;
	case 48: // bne tile row
		gsnBranch(b, !b->z);
		if (!b->z) {
			next = 18;
		}
		break;
	case 49: // ands ip, r4, #7
		r[12] = r[4] & 7;
		b->n = false;
		b->z = !r[12];
		b->cycles += p;
		break;
	case 50: // beq row end
		gsnBranch(b, b->z);
		if (b->z) {
			next = 60;
		}
		break;
	case 60: // add r1, r1, r6
		r[1] += r[6];
		b->cycles += p;
		break;
	case 61: // add r3, r3, #8
		r[3] += 8;
		b->cycles += p;
		break;
	case 62: // cmp r3, r2
		gsnSubs(b, r[3], r[2]);
		b->cycles += p;
		break;
	case 63: // bne row
		gsnBranch(b, !b->z);
		next = b->z ? GS_BLEND_EXIT_IDX : 0;
		break;
	default:
		return false;
	}
	*idx = next;
	return true;
}

// strbgt r5, [r9, #off]
static bool _stepStoreGt(struct GsNative* b, int32_t off) {
	if (!gsnGt(b)) {
		b->cycles += b->p;
		return true;
	}
	if (!gsnRam(b->r[9] + off)) {
		return false;
	}
	gsnStore8(b, b->r[9] + off, b->r[5]);
	return true;
}

static bool _stepMax(struct GsNative* b, bool back, int* idx) {
	uint32_t* r = b->r;
	int32_t p = b->p;
	int i = *idx;
	int next = i + 1;
	switch (i) {
	case 0: // and ip, r3, #56
		r[12] = r[3] & 56;
		b->cycles += p;
		break;
	case 1: // and lr, r3, #0x3C0
		r[14] = r[3] & gsBlendLineMask;
		b->cycles += p;
		break;
	case 2: // orr ip, ip, lr, lsl #4
		r[12] |= r[14] << gsBlendLineShift;
		b->cycles += p;
		break;
	case 3: // add r9, r0, ip
		r[9] = r[0] + r[12];
		b->cycles += p;
		break;
	case 4: // cmp r7, #0
		gsnSubs(b, r[7], 0);
		b->cycles += p;
		break;
	case 5: // beq words
		gsnBranch(b, b->z);
		if (b->z) {
			next = 14;
		}
		break;
	case 6: // add (sub) ip, r1, r7
		r[12] = back ? r[1] - r[7] : r[1] + r[7];
		b->cycles += p;
		break;
	case 53: // add (sub) ip, r1, ip
		r[12] = back ? r[1] - r[12] : r[1] + r[12];
		b->cycles += p;
		break;
	case 7: case 54: case 16: case 21: case 25: case 29: case 32: case 37: case 41: case 45:
		// ldrb r5, [r1], #+-1
		if (!gsnRam(r[1])) {
			return false;
		}
		r[5] = gsnLoad8(b, r[1]);
		r[1] += back ? (uint32_t) -1 : 1;
		break;
	case 8: case 55: // ldrb r8, [r9], #1
		if (!gsnRam(r[9])) {
			return false;
		}
		r[8] = gsnLoad8(b, r[9]++);
		break;
	case 9: case 56: // cmp r5, r8
		gsnSubs(b, r[5], r[8]);
		b->cycles += p;
		break;
	case 10: case 57: case 31: case 47: // strbgt r5, [r9, #-1]
		if (!_stepStoreGt(b, -1)) {
			return false;
		}
		break;
	case 11: case 58: // cmp r1, ip
		gsnSubs(b, r[1], r[12]);
		b->cycles += p;
		break;
	case 12: case 59: // bne pixel loop head
		gsnBranch(b, !b->z);
		if (!b->z) {
			next = i - 5;
		}
		break;
	case 13: case 48: // add r9, r9, #56
		r[9] += 56;
		b->cycles += p;
		break;
	case 14: // lsrs ip, r4, #3
		b->c = (r[4] >> 2) & 1;
		r[12] = r[4] >> 3;
		b->n = false;
		b->z = !r[12];
		b->cycles += p;
		break;
	case 15: // beq tail start
		gsnBranch(b, b->z);
		if (b->z) {
			next = 51;
		}
		break;
	case 17: case 33: // ldr r8, [r9], #4
		if (!gsnRam(r[9])) {
			return false;
		}
		r[8] = gsnLoad32(b, r[9]);
		r[9] += 4;
		break;
	case 18: case 34: // and sl, r8, #0xFF
	case 22: case 38: // and sl, r8, #0xFF00
	case 26: case 42: // and sl, r8, #0xFF0000
		r[10] = r[8] & (0xFFu << (((i - 18) % 16) * 2));
		b->cycles += p;
		break;
	case 19: case 35: // cmp r5, sl
	case 23: case 39: // cmp r5, sl, lsr #8
	case 27: case 43: // cmp r5, sl, lsr #16
		gsnSubs(b, r[5], r[10] >> (((i - 19) % 16) * 2));
		b->cycles += p;
		break;
	case 30: case 46: // cmp r5, r8, lsr #24
		gsnSubs(b, r[5], r[8] >> 24);
		b->cycles += p;
		break;
	case 20: case 36: // strbgt r5, [r9, #-4]
	case 24: case 40: // strbgt r5, [r9, #-3]
	case 28: case 44: // strbgt r5, [r9, #-2]
		if (!_stepStoreGt(b, ((i - 20) % 16) / 4 - 4)) {
			return false;
		}
		break;
	case 49: // subs ip, ip, #1
		gsnSubs(b, r[12], 1);
		r[12] -= 1;
		b->cycles += p;
		break;
	case 50: // bne tile row
		gsnBranch(b, !b->z);
		if (!b->z) {
			next = 16;
		}
		break;
	case 51: // ands ip, r4, #7
		r[12] = r[4] & 7;
		b->n = false;
		b->z = !r[12];
		b->cycles += p;
		break;
	case 52: // beq row end
		gsnBranch(b, b->z);
		if (b->z) {
			next = 60;
		}
		break;
	case 60: // add r1, r1, r6
		r[1] += r[6];
		b->cycles += p;
		break;
	case 61: // add r3, r3, #8
		r[3] += 8;
		b->cycles += p;
		break;
	case 62: // cmp r3, r2
		gsnSubs(b, r[3], r[2]);
		b->cycles += p;
		break;
	case 63: // bne row
		gsnBranch(b, !b->z);
		next = b->z ? GS_BLEND_EXIT_IDX : 0;
		break;
	default:
		return false;
	}
	*idx = next;
	return true;
}

// The transparent copy's single instructions, by word index (see
// gsBlendSigs[GS_BLEND_KEY]): a dedicated stepper, the copy being common (Golden Sun's
// sprite effects; the slot 8 battle's at 0x03006410).
#define GS_BLEND_KEY_EXIT_IDX (GS_BLEND_KEY_WORDS - 1)

// ldrb r5, [r1], #+-1
static bool _stepLdrbSrc(struct GsNative* b, bool back) {
	if (!gsnRam(b->r[1])) {
		return false;
	}
	b->r[5] = gsnLoad8(b, b->r[1]);
	b->r[1] += back ? (uint32_t) -1 : 1;
	return true;
}

// strbne r5, [r9, #off]
static bool _stepStoreNe(struct GsNative* b, int32_t off) {
	if (b->z) {
		b->cycles += b->p;
		return true;
	}
	if (!gsnRam(b->r[9] + off)) {
		return false;
	}
	gsnStore8(b, b->r[9] + off, b->r[5]);
	return true;
}

static bool _stepKey(struct GsNative* b, bool back, int* idx) {
	uint32_t* r = b->r;
	int32_t p = b->p;
	int i = *idx;
	int next = i + 1;
	if (i >= 16 && i <= 39) {
		// The tile row: 8x (ldrb; cmp r5, #0; strbne r5, [r9, #k])
		int k = (i - 16) / 3;
		switch ((i - 16) % 3) {
		case 0:
			if (!_stepLdrbSrc(b, back)) {
				return false;
			}
			break;
		case 1:
			gsnSubs(b, r[5], 0);
			b->cycles += p;
			break;
		default:
			if (!_stepStoreNe(b, k)) {
				return false;
			}
			break;
		}
		*idx = next;
		return true;
	}
	switch (i) {
	case 0: // and ip, r3, #56
		r[12] = r[3] & 56;
		b->cycles += p;
		break;
	case 1: // and lr, r3, #0x3C0
		r[14] = r[3] & gsBlendLineMask;
		b->cycles += p;
		break;
	case 2: // orr ip, ip, lr, lsl #4
		r[12] |= r[14] << gsBlendLineShift;
		b->cycles += p;
		break;
	case 3: // add r9, r0, ip
		r[9] = r[0] + r[12];
		b->cycles += p;
		break;
	case 4: // cmp r7, #0
		gsnSubs(b, r[7], 0);
		b->cycles += p;
		break;
	case 5: // beq words
		gsnBranch(b, b->z);
		if (b->z) {
			next = 14;
		}
		break;
	case 6: // add (sub) ip, r1, r7
		r[12] = back ? r[1] - r[7] : r[1] + r[7];
		b->cycles += p;
		break;
	case 46: // add (sub) ip, r1, ip
		r[12] = back ? r[1] - r[12] : r[1] + r[12];
		b->cycles += p;
		break;
	case 7: case 47: // ldrb r5, [r1], #+-1
		if (!_stepLdrbSrc(b, back)) {
			return false;
		}
		break;
	case 8: case 48: // cmp r5, #0
		gsnSubs(b, r[5], 0);
		b->cycles += p;
		break;
	case 9: case 49: // strbne r5, [r9]
		if (!_stepStoreNe(b, 0)) {
			return false;
		}
		break;
	case 10: case 50: // add r9, r9, #1
		r[9] += 1;
		b->cycles += p;
		break;
	case 11: case 51: // cmp r1, ip
		gsnSubs(b, r[1], r[12]);
		b->cycles += p;
		break;
	case 12: case 52: // bne pixel loop head
		gsnBranch(b, !b->z);
		if (!b->z) {
			next = i - 5;
		}
		break;
	case 13: // add r9, r9, #56
	case 41:
		r[9] += 56;
		b->cycles += p;
		break;
	case 14: // movs ip, r4, lsr #3
		b->c = (r[4] >> 2) & 1;
		r[12] = r[4] >> 3;
		b->n = false;
		b->z = !r[12];
		b->cycles += p;
		break;
	case 15: // beq tail start
		gsnBranch(b, b->z);
		if (b->z) {
			next = 44;
		}
		break;
	case 40: // add r9, r9, #8
		r[9] += 8;
		b->cycles += p;
		break;
	case 42: // subs ip, ip, #1
		gsnSubs(b, r[12], 1);
		r[12] -= 1;
		b->cycles += p;
		break;
	case 43: // bne tile row
		gsnBranch(b, !b->z);
		if (!b->z) {
			next = 16;
		}
		break;
	case 44: // ands ip, r4, #7
		r[12] = r[4] & 7;
		b->n = false;
		b->z = !r[12];
		b->cycles += p;
		break;
	case 45: // beq row end
		gsnBranch(b, b->z);
		if (b->z) {
			next = 53;
		}
		break;
	case 53: // add r1, r1, r6
		r[1] += r[6];
		b->cycles += p;
		break;
	case 54: // add r3, r3, #8
		r[3] += 8;
		b->cycles += p;
		break;
	case 55: // cmp r3, r2
		gsnSubs(b, r[3], r[2]);
		b->cycles += p;
		break;
	case 56: // bne row
		gsnBranch(b, !b->z);
		next = b->z ? GS_BLEND_KEY_EXIT_IDX : 0;
		break;
	default:
		return false;
	}
	*idx = next;
	return true;
}

// Word index -> the unit starting there (or -1), and the unit it belongs to.
static int8_t gsBlendIdxUnit[GS_BLEND_KINDS][GS_BLEND_IDX_MAX];
static int8_t gsBlendIdxIn[GS_BLEND_KINDS][GS_BLEND_IDX_MAX];

static void _indexUnits(void) {
	int k, i, u;
	for (k = 0; k < GS_BLEND_KINDS; ++k) {
		for (i = 0; i < gsBlendWords[k]; ++i) {
			gsBlendIdxUnit[k][i] = -1;
		}
		for (u = GS_UNIT_ROW; u <= GS_UNIT_TILE_HALF; ++u) {
			if (u != GS_UNIT_EXIT) {
				gsBlendIdxUnit[k][gsBlendUnitPc[k][u] / 4] = u;
			}
		}
		int in = GS_UNIT_ROW;
		for (i = 0; i < gsBlendWords[k]; ++i) {
			if (gsBlendIdxUnit[k][i] >= 0) {
				in = gsBlendIdxUnit[k][i];
			}
			gsBlendIdxIn[k][i] = in;
		}
	}
}

// Where the last run stopped short of the copy's end (ARM_PC as between
// steps, 0 for none) and which copy that was; arm.c calls back in there.
uint32_t gsBlendResumePc;
static uint32_t gsBlendResumeBase;
static enum GsBlendKind gsBlendResumeKind;
static bool gsBlendResumeBack;
// gsIwramWriteGen when it stopped: unchanged on resuming, no instruction ran
// in between (arm.c calls back before the one at gsBlendResumePc) and nothing
// else wrote IWRAM, so the copy's code needs no new check.
static uint32_t gsBlendResumeGen;
// ... or a generic run (below) that stopped for the event.
static bool gsBlendResumeGeneric;

/* Generic single ARM steps for the IWRAM code before a copy: the draw
 * routines' clip prologues, which differ per effect (sl set up or not,
 * mirrored clip math). Data processing with an immediate or an
 * immediate-shifted register, mul/mla, ldm/stm on RAM and b, each with
 * isa-arm.c's results, flags and cycles (ARMStep's condition check, the
 * shifter's carry, ARM_WAIT_SMUL, GBAFast*Multiple). Anything else (ADC and
 * friends, register shifts, PC as an operand, S on ldm/stm, ...) returns
 * false with nothing done, and the interpreter takes it. Entered at
 * "push {r5-fp, lr}; add r4, sp, #32"; a run stops before the copy's row
 * op, where gsTryBlendJump's copy path takes over.
 */
#define GS_BLEND_PUSH 0xE92D4FE0u
#define GS_BLEND_PUSH_NEXT 0xE28D4020u
#define GS_BLEND_GENERIC_MAX 64

uint32_t GBAFastLoadMultiple(struct ARMCore* cpu, uint32_t address, int mask, enum LSMDirection direction, int* cycleCounter);
uint32_t GBAFastStoreMultiple(struct ARMCore* cpu, uint32_t address, int mask, enum LSMDirection direction, int* cycleCounter);

static bool _genCondition(struct GsNative* b, uint32_t cond) {
	switch (cond) {
	case 0x0: return b->z;
	case 0x1: return !b->z;
	case 0x2: return b->c;
	case 0x3: return !b->c;
	case 0x4: return b->n;
	case 0x5: return !b->n;
	case 0x6: return b->v;
	case 0x7: return !b->v;
	case 0x8: return b->c && !b->z;
	case 0x9: return !b->c || b->z;
	case 0xA: return b->n == b->v;
	case 0xB: return b->n != b->v;
	case 0xC: return !b->z && b->n == b->v;
	case 0xD: return b->z || b->n != b->v;
	default: return true;
	}
}

// Operand 2 of a data processing op (isa-arm.c _immediate / _shift*
// without a register shift) and the shifter carry. False for a register
// shift or PC as rm.
static bool _genOperand(struct GsNative* b, uint32_t op, uint32_t* value, bool* carry) {
	if (op & 0x02000000) {
		int rotate = (op & 0xF00) >> 7;
		uint32_t imm = op & 0xFF;
		if (!rotate) {
			*value = imm;
			*carry = b->c;
		} else {
			*value = ROR(imm, rotate);
			*carry = *value >> 31;
		}
		return true;
	}
	int rm = op & 0xF;
	if ((op & 0x10) || rm == ARM_PC) {
		return false;
	}
	uint32_t m = b->r[rm];
	int imm = (op >> 7) & 0x1F;
	switch ((op >> 5) & 3) {
	case 0: // LSL
		if (!imm) {
			*value = m;
			*carry = b->c;
		} else {
			*value = m << imm;
			*carry = (m >> (32 - imm)) & 1;
		}
		break;
	case 1: // LSR (#0 = #32)
		if (imm) {
			*value = m >> imm;
			*carry = (m >> (imm - 1)) & 1;
		} else {
			*value = 0;
			*carry = m >> 31;
		}
		break;
	case 2: // ASR (#0 = #32)
		if (imm) {
			*value = (uint32_t) ((int32_t) m >> imm);
			*carry = (m >> (imm - 1)) & 1;
		} else {
			*carry = m >> 31;
			*value = *carry ? 0xFFFFFFFFu : 0;
		}
		break;
	default: // ROR (#0 = RRX)
		if (imm) {
			*value = ROR(m, imm);
			*carry = (m >> (imm - 1)) & 1;
		} else {
			*value = ((uint32_t) b->c << 31) | (m >> 1);
			*carry = m & 1;
		}
		break;
	}
	return true;
}

// One instruction `op` at `pc`; *next is where the next one is.
static bool _genStep(struct GsNative* b, struct ARMCore* cpu, uint32_t pc, uint32_t op, uint32_t* next) {
	uint32_t* r = b->r;
	uint32_t cond = op >> 28;
	if (cond == 0xF) {
		return false;
	}
	*next = pc + WORD_SIZE_ARM;
	if (cond != 0xE && !_genCondition(b, cond)) {
		b->cycles += b->p;
		return true;
	}
	switch ((op >> 25) & 7) {
	case 0:
	case 1: {
		if ((op & 0x0E000090) == 0x00000090) {
			// mul / mla (no S); other extension space ops aren't taken.
			if ((op & 0x0FE000F0) != 0x00000090 && (op & 0x0FE000F0) != 0x00200090) {
				return false;
			}
			int rd = (op >> 16) & 0xF;
			int rn = (op >> 12) & 0xF;
			int rs = (op >> 8) & 0xF;
			int rm = op & 0xF;
			if (rd == ARM_PC || rn == ARM_PC || rs == ARM_PC || rm == ARM_PC) {
				return false;
			}
			if (op & 0x00200000) {
				r[rd] = gsnMla(b, r[rm], r[rs], r[rn]);
			} else {
				r[rd] = gsnMul(b, r[rm], r[rs]);
			}
			return true;
		}
		int opcode = (op >> 21) & 0xF;
		bool s = op & 0x00100000;
		int rd = (op >> 12) & 0xF;
		int rn = (op >> 16) & 0xF;
		if ((opcode >= 0x8 && opcode <= 0xB && !s) || opcode == 0x5 || opcode == 0x6 || opcode == 0x7 || rd == ARM_PC ||
		    (rn == ARM_PC && opcode != 0xD && opcode != 0xF)) {
			return false;
		}
		uint32_t m;
		bool carry;
		if (!_genOperand(b, op, &m, &carry)) {
			return false;
		}
		uint32_t n = r[rn];
		uint32_t d;
		switch (opcode) {
		case 0x0: d = n & m; break; // and
		case 0x1: d = n ^ m; break; // eor
		case 0x2: d = s ? gsnSubs(b, n, m) : n - m; break; // sub
		case 0x3: d = s ? gsnSubs(b, m, n) : m - n; break; // rsb
		case 0x4: d = s ? gsnAdds(b, n, m) : n + m; break; // add
		case 0x8: d = n & m; break; // tst
		case 0x9: d = n ^ m; break; // teq
		case 0xA: d = gsnSubs(b, n, m); break; // cmp
		case 0xB: d = gsnAdds(b, n, m); break; // cmn
		case 0xC: d = n | m; break; // orr
		case 0xD: d = m; break; // mov
		case 0xE: d = n & ~m; break; // bic
		default: d = ~m; break; // mvn
		}
		if (s && opcode != 0x2 && opcode != 0x3 && opcode != 0x4 && opcode != 0xA && opcode != 0xB) {
			b->n = d >> 31;
			b->z = !d;
			b->c = carry;
		}
		if (opcode < 0x8 || opcode > 0xB) {
			r[rd] = d;
		}
		b->cycles += b->p;
		return true;
	}
	case 2: {
		// ldr / str / ldrb / strb with an immediate offset, on RAM (the copy
		// loops: ldrb r5, [r1], #1; ldr r8, [r9], #4; strbgt r5, [r9, #-k]).
		bool pre = op & 0x01000000;
		bool up = op & 0x00800000;
		bool byte = op & 0x00400000;
		bool wb = op & 0x00200000;
		bool load = op & 0x00100000;
		int rn = (op >> 16) & 0xF;
		int rd = (op >> 12) & 0xF;
		uint32_t offset = op & 0xFFF;
		if (rn == ARM_PC || rd == ARM_PC || (rd == rn && (wb || !pre))) {
			return false;
		}
		uint32_t base = r[rn];
		uint32_t moved = up ? base + offset : base - offset;
		uint32_t address = pre ? moved : base;
		if (!gsnRam(address) || (!byte && !gsnRam(address + 3))) {
			return false;
		}
		if (load) {
			r[rd] = byte ? gsnLoad8(b, address) : gsnLoad32(b, address);
		} else if (byte) {
			gsnStore8(b, address, r[rd]);
		} else {
			gsnStore32(b, address, r[rd]);
		}
		if (!pre || wb) {
			r[rn] = moved;
		}
		return true;
	}
	case 4: {
		// ldm / stm: no S, no PC in the list, on RAM.
		int mask = op & 0xFFFF;
		int rn = (op >> 16) & 0xF;
		if ((op & 0x00400000) || !mask || (mask & 0x8000) || rn == ARM_PC) {
			return false;
		}
		bool up = op & 0x00800000;
		int count = popcount32(mask);
		uint32_t low = up ? r[rn] : r[rn] - count * 4;
		if (!gsnRam(low) || !gsnRam(low + count * 4 - 1)) {
			return false;
		}
		enum LSMDirection direction = (enum LSMDirection) (((op & 0x01000000) ? LSM_B : 0) | (up ? 0 : LSM_D));
		int cycles = 0;
		uint32_t address;
		if (op & 0x00100000) {
			address = GBAFastLoadMultiple(cpu, r[rn], mask, direction, &cycles);
			if ((op & 0x00200000) && !(mask & (1 << rn))) {
				r[rn] = address;
			}
		} else {
			address = GBAFastStoreMultiple(cpu, r[rn], mask, direction, &cycles);
			if (op & 0x00200000) {
				r[rn] = address;
			}
		}
		b->cycles += b->p + cycles + b->ns;
		return true;
	}
	case 5:
		// b (bl calls out: not taken)
		if (op & 0x01000000) {
			return false;
		}
		*next = pc + 2 * WORD_SIZE_ARM + ((int32_t) (op << 8) >> 6);
		b->cycles += b->p + b->branch;
		return true;
	default:
		return false;
	}
}

// From the push (or where the last generic run stopped) up to the copy's
// row op, single steps while they start before the next event.
static bool _genRun(struct ARMCore* cpu, struct GBA* gba) {
	if (!gsnUsable(cpu, gba)) {
		return false;
	}
	struct GsNative b;
	gsnBegin(&b, cpu, gba);
	uint32_t pc = cpu->gprs[ARM_PC] - WORD_SIZE_ARM;
	int steps = 0;
	bool event = false;
	while (steps < GS_BLEND_GENERIC_MAX && gsnIwram(pc)) {
		uint32_t op;
		LOAD_32(op, pc & (GBA_SIZE_IWRAM - 4), gba->memory.iwram);
		if (op == GS_BLEND_ROW_OP) {
			break;
		}
		if (b.cycles >= cpu->nextEvent) {
			event = true;
			break;
		}
		uint32_t next;
		if (!_genStep(&b, cpu, pc, op, &next)) {
			break;
		}
		pc = next;
		++steps;
	}
	if (!steps) {
		return false;
	}
	gsnEnd(&b, cpu, pc);
	if (event) {
		gsBlendResumePc = pc + WORD_SIZE_ARM;
		gsBlendResumeGeneric = true;
	}
	gsBlendGenericSteps += steps;
	return true;
}

// A draw routine's prologue whole, from its push to its first row or to its
// end if nothing of the picture shows: the arguments fetched, the picture
// clipped to the canvas (its size patched in by the game), the first row's
// unaligned pixels counted. Four forms (plain, flipped across, down, both),
// each also with the adding blends' constant. Hundreds of sparks a frame are
// little more than this. Returns 0 (not known, or it could reach the next
// event: the generic steps), 1 at the row op, 2 at the routine's end.
#define GS_PRO_REST 32 // words after the form's own
enum { GS_PRO_PLAIN, GS_PRO_ACROSS, GS_PRO_DOWN, GS_PRO_BOTH };
static const uint8_t gsProHead[4] = { 1, 3, 4, 3 };
static const uint32_t gsProSig[2][4] = {
	{ 0xE20B768Du, 0x5E82A409u, 0xB4871269u, 0xDDAAE48Fu },
	{ 0x85A2E35Bu, 0xF8D5FD97u, 0x7E6C21BDu, 0x7BFDBD11u },
};
unsigned gsBlendPrologues = 0;

static int _prologueRun(struct ARMCore* cpu, struct GBA* gba) {
	const uint32_t pc = cpu->gprs[ARM_PC] - WORD_SIZE_ARM;
	const uint32_t off = pc & (GBA_SIZE_IWRAM - 1);
	const uint32_t sp = cpu->gprs[ARM_SP];
	const uint32_t spOff = sp & (GBA_SIZE_IWRAM - 1);
	if (!gsnIwram(pc) || (pc & 3) || off > GBA_SIZE_IWRAM - 48 * 4 || !gsnIwram(sp) || (sp & 3) || spOff < 32 || spOff > GBA_SIZE_IWRAM - 8 ||
	    (spOff > off && spOff - 32 < off + 48 * 4) || !gsnUsable(cpu, gba)) {
		return 0;
	}
	uint32_t* iwram = (uint32_t*) gba->memory.iwram;
	const uint32_t* w = &iwram[off >> 2];
	const bool adds = w[3] == 0xE3A0A040u;
	const uint32_t own = w[adds ? 6 : 3];
	const int form = own == 0xE3A06000u ? GS_PRO_PLAIN : own == 0xE0816004u ? GS_PRO_ACROSS : own == 0xE2456001u ? GS_PRO_DOWN : GS_PRO_BOTH;
	const int q = 3 + 3 * adds + gsProHead[form];
	const uint32_t* e = &w[q];
	uint32_t h = GS_SIG_SEED;
	int i;
	for (i = 0; i < q + 5; ++i) {
		h = gsSigStep(h, w[i]);
	}
	h = gsSigStep(gsSigStep(gsSigStep(h, e[5] & ~0xFFFu), e[6] & ~0xFFFu), e[7]);
	h = gsSigStep(h, e[8] & 0xFF000000u);
	for (i = 9; i < 15; ++i) {
		h = gsSigStep(h, e[i]);
	}
	h = gsSigStep(gsSigStep(gsSigStep(gsSigStep(h, e[15] & ~0xFFFu), e[16]), e[17] & ~0xFFFu), e[18]);
	h = gsSigStep(h, e[19] & 0xFF000000u);
	for (i = 20; i < GS_PRO_REST; ++i) {
		h = gsSigStep(h, e[i]);
	}
	if (h != gsProSig[adds][form] || ((e[5] ^ e[6]) & 0xFFF) || ((e[15] ^ e[17]) & 0xFFF) || ((e[8] - e[19] - 11) & 0xFFFFFF)) {
		return 0;
	}
	const int32_t tall = ROR(e[5] & 0xFF, ((e[5] >> 8) & 15) * 2), wide = ROR(e[15] & 0xFF, ((e[15] >> 8) & 15) * 2);
	struct GsNative b;
	gsnBegin(&b, cpu, gba);
	// (In IWRAM an instruction is a cycle, a taken branch two more; the stack too.)
	if (b.p != 1 || b.ns || b.branch != 2 || b.cycles + 64 > cpu->nextEvent) {
		return 0;
	}
	uint32_t* r = b.r;
	uint32_t* args = &iwram[spOff >> 2];
	uint32_t* saved = args - 8;
	for (i = 0; i < 7; ++i) {
		saved[i] = r[5 + i];
	}
	saved[7] = r[14];
	++gsIwramWriteGen;
	r[13] = sp - 32;
	int32_t cycles = b.cycles + 9 + 1 + 4;
	uint32_t w0 = args[0], h0 = args[1];
	uint32_t from = r[1], x = r[2], y = r[3], skip, ip;
	if (adds) {
		r[10] = 0x40404040u;
		cycles += 3;
	}
	switch (form) {
	case GS_PRO_PLAIN:
		skip = 0;
		cycles += 1;
		break;
	case GS_PRO_ACROSS:
		from += w0 - 1;
		skip = w0 << 1;
		cycles += 3;
		break;
	case GS_PRO_DOWN:
		from += (h0 - 1) * w0;
		skip = -w0 << 1;
		cycles += 5 + gsnMulWait(w0);
		break;
	default:
		from += w0 * h0 - 1;
		skip = 0;
		cycles += 4 + gsnMulWait(h0);
		break;
	}
	// Above the canvas, and below it.
	cycles += 5; // (rsbs and its three, and the compare's add)
	if ((int32_t) -y >= 0) {
		h0 += y;
		from += (form >= GS_PRO_DOWN ? y : -y) * w0;
		y = 0;
		cycles += 1 + gsnMulWait(w0);
	}
	cycles += 4;
	ip = y + h0;
	if ((int32_t) ip > tall) {
		h0 = tall - y;
	}
	int what = 1;
	uint32_t lead = r[7];
	if ((int32_t) h0 <= 0) {
		cycles += 2;
		gsnSubs(&b, h0, 0);
		what = 2;
		goto out;
	}
	// To its left, and to its right.
	cycles += 5;
	if ((int32_t) -x >= 0) {
		w0 += x;
		if (form & 1) {
			skip += x;
			from += x;
		} else {
			skip -= x;
			from -= x;
		}
		x = 0;
	}
	cycles += 6;
	ip = x + w0;
	if ((int32_t) ip > wide) {
		skip = form & 1 ? skip - (ip - wide) : skip + (ip - wide);
		w0 = wide - x;
	}
	ip -= wide;
	if ((int32_t) w0 <= 0) {
		cycles += 2;
		gsnSubs(&b, w0, 0);
		what = 2;
		goto out;
	}
	cycles += 2 + 6;
	lead = x & 7;
	if (lead) {
		cycles += 4;
		lead = 8 - lead;
		uint32_t rest = gsnSubs(&b, w0, lead);
		if (b.n != b.v) {
			lead += rest;
			rest = 0;
		}
		w0 = rest;
	} else {
		cycles += 2;
		b.n = false;
		b.z = true;
		b.c = true;
		b.v = false;
	}
	ip = x >> 3;
	r[0] += (x & 7) + (ip << 6);
	y <<= 3;
	x = y + (h0 << 3);
out:
	r[1] = from;
	r[2] = x;
	r[3] = y;
	r[4] = w0;
	r[5] = h0;
	r[6] = skip;
	r[7] = lead;
	r[12] = ip;
	b.cycles = cycles;
	gsnEnd(&b, cpu, what == 1 ? pc + (q + GS_PRO_REST) * 4 : pc + (q + 8 + 2) * 4 + ((int32_t) (e[8] << 8) >> 6));
	++gsBlendPrologues;
	return what;
}

static bool _codeMatches(struct GBA* gba, uint32_t base, const struct GsBlendSig* code) {
	int words = code->words;
	if ((base >> BASE_OFFSET) != GBA_REGION_IWRAM || (base & 3) ||
	    (base & (GBA_SIZE_IWRAM - 1)) > GBA_SIZE_IWRAM - words * 4) {
		return false;
	}
	const uint32_t* w = (const uint32_t*) ((const uint8_t*) gba->memory.iwram + (base & (GBA_SIZE_IWRAM - 1)));
	const uint32_t w1 = w[1], w2 = w[2];
	if ((w1 & ~0xFFu) != (GS_BLEND_LINE_W1 & ~0xFFu) || (w2 & ~0xF80u) != (GS_BLEND_LINE_W2 & ~0xF80u) || !(w2 & 0xF80)) {
		return false;
	}
	uint32_t h = gsSigStep(gsSigStep(gsSigStep(GS_SIG_SEED, w[0]), GS_BLEND_LINE_W1), GS_BLEND_LINE_W2);
	int i;
	for (i = 3; i < words; ++i) {
		h = gsSigStep(h, w[i]);
	}
	if (h != code->sig) {
		return false;
	}
	gsBlendLineMask = (w1 & 0xFF) << 6;
	gsBlendLineShift = (w2 >> 7) & 31;
	return true;
}

// The only copy that can start at `base`, told apart by the words that differ
// between them (4: MAXW's mov lr, fp; 5: beq's offset; 7 or MAXW's 8:
// ldrb's direction), so a row entry compares one template whole rather than
// up to six.
static const struct GsBlendSig* _rowCode(struct GBA* gba, uint32_t base, enum GsBlendKind* kind, bool* back) {
	if ((base >> BASE_OFFSET) != GBA_REGION_IWRAM || (base & 3) ||
	    (base & (GBA_SIZE_IWRAM - 1)) > GBA_SIZE_IWRAM - GS_BLEND_MAXW_WORDS * 4) {
		return NULL;
	}
	const uint32_t* w = (const uint32_t*) ((const uint8_t*) gba->memory.iwram + (base & (GBA_SIZE_IWRAM - 1)));
	if (w[4] == GS_BLEND_MAXW_W4) {
		*kind = GS_BLEND_MAXW;
		*back = w[8] == GS_BLEND_LDRB_SRC_BACK;
	} else {
			*kind = w[8] == GS_BLEND_KEY_W8 ? GS_BLEND_KEY : w[5] == GS_BLEND_MAX_W5 ? GS_BLEND_MAX : GS_BLEND_ADD;
		*back = w[7] == GS_BLEND_LDRB_SRC_BACK;
		if (*kind == GS_BLEND_KEY && !gsBlendKeyEnabled) {
			return NULL;
		}
	}
	return _kindCode(*kind, *back);
}

// Which copy's lead/tail loop starts at `pc`; the last match is remembered
// (still checked word for word) and so is the last miss, until a row entry
// matches again (a new overlay).
static uint32_t gsBlendMissPc;

static bool _pixelLoop(struct GBA* gba, uint32_t pc, bool back, enum GsBlendKind* kind, enum GsBlendUnit* unit,
                       uint32_t* base) {
	static uint32_t hitPc;
	static enum GsBlendKind hitKind;
	static enum GsBlendUnit hitUnit;
	static bool hitBack;
	if (pc == hitPc && back == hitBack) {
		*kind = hitKind;
		*unit = hitUnit;
		*base = pc - gsBlendUnitPc[hitKind][hitUnit];
		if (_codeMatches(gba, *base, _kindCode(hitKind, back))) {
			return true;
		}
	} else if (pc == gsBlendMissPc) {
		return false;
	}
	int k, u;
	for (k = GS_BLEND_MAX; k <= (gsBlendKeyEnabled ? GS_BLEND_KEY : GS_BLEND_MAXW); ++k) {
		for (u = 0; u < 2; ++u) {
			enum GsBlendUnit un = u ? GS_UNIT_TAIL : GS_UNIT_LEAD;
			uint32_t b = pc - gsBlendUnitPc[k][un];
			if (_codeMatches(gba, b, _kindCode(k, back))) {
				hitPc = pc;
				hitBack = back;
				hitKind = *kind = k;
				hitUnit = *unit = un;
				*base = b;
				return true;
			}
		}
	}
	gsBlendMissPc = pc;
	hitPc = 0;
	return false;
}

// A tile row's first or second half starting at `pc`.
static bool _tileEntry(struct GBA* gba, uint32_t pc, enum GsBlendKind kind, const struct GsBlendSig* code,
                       enum GsBlendUnit* unit, uint32_t* base) {
	*unit = GS_UNIT_TILE_ROW;
	*base = pc - gsBlendUnitPc[kind][GS_UNIT_TILE_ROW];
	if (_codeMatches(gba, *base, code)) {
		return true;
	}
	*unit = GS_UNIT_TILE_HALF;
	*base = pc - gsBlendUnitPc[kind][GS_UNIT_TILE_HALF];
	return _codeMatches(gba, *base, code);
}

#ifdef GS_PERF_LOG
// Copies the templates don't know (another overlay's compile of a row
// loop, or another blend): their code, once per distinct copy, to
// sdmc:/3ds/mgba/blend_variants.log, for new templates.
static void _logVariant(struct GBA* gba, uint32_t base) {
	static uint32_t seen[32];
	static int nSeen = 0;
	if (!gsnIwram(base) || nSeen >= 32) {
		return;
	}
	const uint8_t* iw = (const uint8_t*) gba->memory.iwram;
	uint32_t at = base & (GBA_SIZE_IWRAM - 4);
	uint32_t hash = base;
	int i;
	for (i = 0; i < 72 && at + i * 4 < GBA_SIZE_IWRAM; ++i) {
		uint32_t w;
		LOAD_32(w, at + i * 4, iw);
		hash = hash * 31 + w;
	}
	for (i = 0; i < nSeen; ++i) {
		if (seen[i] == hash) {
			return;
		}
	}
	seen[nSeen++] = hash;
	FILE* f = fopen("sdmc:/3ds/mgba/blend_variants.log", "a");
	if (!f) {
		return;
	}
	fprintf(f, "base=%08X words:", (unsigned) base);
	for (i = 0; i < 72 && at + i * 4 < GBA_SIZE_IWRAM; ++i) {
		uint32_t w;
		LOAD_32(w, at + i * 4, iw);
		fprintf(f, " %08X", (unsigned) w);
	}
	fprintf(f, "\n");
	fclose(f);
}
#endif

// Whole rows of the lighter-of-both and adding copies, from a row's head:
// each while its longest time ends by the event, with its memory checked
// once and its scratch registers written back at the end only. (The units
// above, one by one, are for what is left before an event.) Returns the rows
// run; `*idx` is then the next row's head or the copy's end.
unsigned gsBlendRows = 0;
static inline __attribute__((always_inline)) unsigned _blendRows(struct GsNative* b, const bool add, const bool back, const int32_t ne, const int exitIdx, int* idx) {
	uint32_t* const r = b->r;
	const uint32_t lead = r[7], tiles = r[4] >> 3, tail = r[4] & 7;
	const uint32_t to = r[0], source = r[1] >> BASE_OFFSET;
	if (b->p != 1 || b->ns || b->branch != 2 || lead > 7 || r[4] >= 0x400 || !gsnRam(to) || !gsnRam(r[1]) || (tiles && ((to + lead) & 3))) {
		return 0;
	}
	const bool toIw = gsnIwram(to), fromIw = source == GBA_REGION_IWRAM;
	const uint32_t toSize = toIw ? GBA_SIZE_IWRAM : GBA_SIZE_EWRAM, fromSize = fromIw ? GBA_SIZE_IWRAM : GBA_SIZE_EWRAM;
	const uint32_t canvas = to & (toSize - 1);
	const uint32_t lineMask = gsBlendLineMask;
	const int lineShift = gsBlendLineShift;
	const uint32_t reach = (lineMask << lineShift) + 56 + 64 * (tiles + 2);
	if (canvas + reach > toSize) {
		return 0;
	}
	uint8_t* const ram = toIw ? (uint8_t*) b->mem->iwram : (uint8_t*) b->mem->wram;
	const uint8_t* const src = fromIw ? (const uint8_t*) b->mem->iwram : (const uint8_t*) b->mem->wram;
	const uint32_t wide = lead + r[4];
	// A row's cycles, with no pixel stored for the lighter-of-both ones.
	const int32_t sl = 3 + (fromIw ? 0 : b->ew16), dl = 3 + (toIw ? 0 : b->ew16), ds = 2 + (toIw ? 0 : b->ew16);
	const int32_t dl32 = 3 + (toIw ? 0 : b->ew32), ds32 = 2 + (toIw ? 0 : b->ew32);
	const int32_t pixel = 3 + (add ? sl + dl + 4 + ds : sl + dl + 3);
	const int32_t half = add ? 4 * sl + dl32 + 8 + ds32 : 4 * sl + dl32 + 11;
	int32_t cost = 5 + 1 + 1 + 6;
	cost += lead ? 2 + (int32_t) lead * pixel - 2 + 1 : 3;
	cost += tiles ? 1 + (int32_t) tiles * (2 * half + 5) - 2 : 3;
	cost += tail ? 2 + (int32_t) tail * pixel - 2 : 3;
	const int32_t worst = cost + (add ? 0 : (int32_t) wide * (ds - 1));
	const uint32_t past = r[2], skip = r[6], high = r[10];
	uint32_t from = r[1], y = r[3], line = 0, at = 0, fromEnd = 0;
	uint32_t s5 = r[5], s8 = r[8], s10 = r[10];
	int32_t cycles = b->cycles;
	unsigned rows = 0;
	bool more = true;
	while (more && cycles + worst <= ne) {
		const uint32_t off = from & (fromSize - 1);
		const uint32_t lowest = back ? off - (wide - 1) : off;
		if ((from >> BASE_OFFSET) != source || lowest + wide > fromSize || lowest >= fromSize ||
		    (toIw == fromIw && lowest < canvas + reach && lowest + wide > canvas)) {
			break;
		}
		const uint8_t* s = &src[off];
		line = y & lineMask;
		at = canvas + ((y & 56) | (line << lineShift));
		uint8_t* d = &ram[at];
		uint32_t stores = 0;
		uint32_t n;
#define GS_BLEND_PIXELS(COUNT) \
		for (n = (COUNT); n; --n) { \
			s5 = *s; \
			s += back ? -1 : 1; \
			s8 = *d; \
			if (add) { \
				s5 += s8; \
				if (s5 >= 63) { \
					s5 = 63; \
				} \
				*d = s5; \
			} else if (s5 > s8) { \
				*d = s5; \
				++stores; \
			} \
			++d; \
		}
		if (lead) {
			GS_BLEND_PIXELS(lead);
			d += 56;
		}
		if (tiles) {
			uint32_t four = 0;
			for (n = 2 * tiles; n; --n) {
				LOAD_32(s8, 0, d);
				if (back) {
					memcpy(&four, s - 3, 4);
					four = __builtin_bswap32(four);
					s -= 4;
				} else {
					memcpy(&four, s, 4);
					s += 4;
				}
				if (add) {
					s8 += four;
					s5 = s8 & high;
					s8 &= ~high;
					s5 -= s5 >> 6;
					s8 |= s5;
					STORE_32(s8, 0, d);
				} else if (four) {
					// (Nothing to compare where the picture is empty.)
					uint32_t one = four & 0xFF;
					if (one > (s8 & 0xFF)) {
						d[0] = one;
						++stores;
					}
					one = (four >> 8) & 0xFF;
					if (one > ((s8 >> 8) & 0xFF)) {
						d[1] = one;
						++stores;
					}
					one = (four >> 16) & 0xFF;
					if (one > ((s8 >> 16) & 0xFF)) {
						d[2] = one;
						++stores;
					}
					one = four >> 24;
					if (one > s8 >> 24) {
						d[3] = one;
						++stores;
					}
				}
				d += n & 1 ? 60 : 4;
			}
			if (!add) {
				s5 = four >> 24;
				s10 = s8 & 0xFF0000u;
			}
		}
		GS_BLEND_PIXELS(tail);
#undef GS_BLEND_PIXELS
		from += back ? -wide : wide;
		fromEnd = from;
		from += skip;
		at = d - ram;
		y += 8;
		more = y != past;
		cycles += cost + (add ? 0 : (int32_t) stores * (ds - 1));
		++rows;
	}
	if (!rows) {
		return 0;
	}
	if (!more) {
		cycles -= 2;
	}
	r[1] = from;
	r[3] = y;
	r[5] = s5;
	r[8] = s8;
	r[9] = to - canvas + at;
	r[10] = s10;
	r[12] = tail ? fromEnd : 0;
	r[14] = line;
	gsnSubs(b, y, past);
	b->cycles = cycles;
	gsIwramWriteGen += toIw;
	gsBlendRows += rows;
	*idx = more ? 0 : exitIdx;
	return rows;
}

// Called before ARM-mode steps (arm.c) at the entries below and at
// gsBlendResumePc. Returns true when it ran at least one instruction; the
// CPU is then where the interpreter would be.
static bool _blendJump(struct ARMCore* cpu) {
	uint32_t op = cpu->prefetch[0];
	bool resume = (uint32_t) cpu->gprs[ARM_PC] == gsBlendResumePc;
	bool push = op == GS_BLEND_PUSH && cpu->prefetch[1] == GS_BLEND_PUSH_NEXT;
	if (!resume && !push && op != GS_BLEND_ROW_OP && op != GS_BLEND_LDRB_SRC && op != GS_BLEND_LDRB_SRC_BACK &&
	    op != 0xE5998000u) {
		return false;
	}
	if (!gsHleBlendEnabled) {
		return false;
	}
	if (!resume && push) {
		// Its usual ways in one go, and on to the rows.
		int what = _prologueRun(cpu, (struct GBA*) cpu->master);
		if (what) {
			if (what == 1) {
				_blendJump(cpu);
			}
			return true;
		}
	}
	if ((resume && gsBlendResumeGeneric) || (!resume && push)) {
		// A draw routine's prologue.
		gsBlendResumePc = 0;
		gsBlendResumeGeneric = false;
		return _genRun(cpu, (struct GBA*) cpu->master);
	}
	static bool indexed;
	if (!indexed) {
		indexed = true;
		_indexUnits();
	}
	// Between steps ARM_PC is one word past the next instruction.
	uint32_t pc = cpu->gprs[ARM_PC] - WORD_SIZE_ARM;
	struct GBA* gba = (struct GBA*) cpu->master;
	enum GsBlendKind kind;
	enum GsBlendUnit unit = GS_UNIT_ROW;
	uint32_t base;
	bool back = false;
	int idx = -1;
	if (resume) {
		// Inside a copy, wherever the last run stopped.
		gsBlendResumePc = 0;
		base = gsBlendResumeBase;
		kind = gsBlendResumeKind;
		back = gsBlendResumeBack;
		const struct GsBlendSig* code = _kindCode(kind, back);
		if (pc - base >= (uint32_t) (gsBlendWords[kind] - 1) * 4 ||
		    (gsBlendResumeGen != gsIwramWriteGen && !_codeMatches(gba, base, code))) {
			return false;
		}
		if (kind == GS_BLEND_KEY && !gsBlendKeyEnabled) {
			return false;
		}
		idx = (pc - base) / 4;
	} else if (op == GS_BLEND_ROW_OP) {
		base = pc;
		unit = GS_UNIT_ROW;
		const struct GsBlendSig* code = _rowCode(gba, base, &kind, &back);
		if (!code || !_codeMatches(gba, base, code)) {
#ifdef GS_PERF_LOG
			_logVariant(gba, base);
#endif
			return false;
		}
		gsBlendMissPc = 0;
	} else if ((op == GS_BLEND_LDRB_SRC || op == GS_BLEND_LDRB_SRC_BACK) && cpu->prefetch[1] == 0xE4998004u) {
		kind = GS_BLEND_MAX;
		back = op == GS_BLEND_LDRB_SRC_BACK;
		if (!_tileEntry(gba, pc, kind, _kindCode(kind, back), &unit, &base)) {
			kind = GS_BLEND_MAXW;
			if (!_tileEntry(gba, pc, kind, _kindCode(kind, back), &unit, &base)) {
				return false;
			}
		}
	} else if (op == 0xE5998000u && (cpu->prefetch[1] == GS_BLEND_LDRB_SRC || cpu->prefetch[1] == GS_BLEND_LDRB_SRC_BACK)) {
		kind = GS_BLEND_ADD;
		back = cpu->prefetch[1] == GS_BLEND_LDRB_SRC_BACK;
		if (!_tileEntry(gba, pc, kind, _kindCode(GS_BLEND_ADD, back), &unit, &base)) {
			return false;
		}
	} else if ((op == GS_BLEND_LDRB_SRC || op == GS_BLEND_LDRB_SRC_BACK) && cpu->prefetch[1] == 0xE4D98001u) {
		// Head of the lead or tail pixel loop: where the interpreter goes on
		// after a unit didn't fit before an event (tiny effect sprites spend
		// most of their rows here).
		back = op == GS_BLEND_LDRB_SRC_BACK;
		if (!_pixelLoop(gba, pc, back, &kind, &unit, &base)) {
			return false;
		}
	} else {
		return false;
	}
	// Plain memory handlers only (the cheat/debugger hooks replace them).
	if (!gsnUsable(cpu, gba)) {
		return false;
	}

	struct GsNative b;
	gsnBegin(&b, cpu, gba);
	if (idx < 0) {
		idx = gsBlendUnitPc[kind][unit] / 4;
	}
	// Whole units while they fit before the event, single instructions up
	// to the event when they don't.
	unsigned units = 0, steps = 0;
	bool ram = true;
	const int exitIdx = gsBlendWords[kind] - 1;
	while (idx != exitIdx) {
		if (!idx && (kind == GS_BLEND_MAX || kind == GS_BLEND_ADD)) {
			unsigned rows;
			if (kind == GS_BLEND_MAX) {
				rows = back ? _blendRows(&b, false, true, cpu->nextEvent, exitIdx, &idx) : _blendRows(&b, false, false, cpu->nextEvent, exitIdx, &idx);
			} else {
				rows = back ? _blendRows(&b, true, true, cpu->nextEvent, exitIdx, &idx) : _blendRows(&b, true, false, cpu->nextEvent, exitIdx, &idx);
			}
			if (rows) {
				units += rows;
				continue;
			}
		}
		int u = gsBlendIdxUnit[kind][idx];
		if (u >= 0 && b.cycles + _unitMax(&b, kind, u) <= cpu->nextEvent && _unitRam(&b, u, back)) {
			idx = gsBlendUnitPc[kind][_runUnit(&b, kind, u, back)] / 4;
			++units;
			continue;
		}
		if (b.cycles >= cpu->nextEvent) {
			break;
		}
		if (kind == GS_BLEND_KEY) {
			if (!_stepKey(&b, back, &idx)) {
				ram = false;
				break;
			}
		} else if (kind == GS_BLEND_MAXW) {
			// No stepper of its own: the generic one, on the code itself.
			uint32_t at = base + idx * 4;
			uint32_t word;
			LOAD_32(word, at & (GBA_SIZE_IWRAM - 4), gba->memory.iwram);
			uint32_t next;
			if (!_genStep(&b, cpu, at, word, &next) || next - base > (uint32_t) exitIdx * 4) {
				ram = false;
				break;
			}
			idx = (next - base) / 4;
		} else if (!(kind == GS_BLEND_MAX ? _stepMax(&b, back, &idx) : _stepAdd(&b, back, &idx))) {
			ram = false;
			break;
		}
		++steps;
	}
#if defined(GS_PERF_LOG) || defined(GS_DIAGNOSTICS)
	if (idx != exitIdx) {
		if (ram) {
			++gsBlendStopFit[gsBlendIdxIn[kind][idx]];
		} else {
			++gsBlendStopRam[gsBlendIdxIn[kind][idx]];
			gsBlendRamR1 = b.r[1];
			gsBlendRamR9 = b.r[9];
		}
	}
#else
	UNUSED(ram);
#endif
	if (!units && !steps) {
		return false;
	}
	gsnEnd(&b, cpu, base + idx * 4);
	// Stopped for the event: go on from here next time. (Before a non-RAM
	// access the interpreter takes that instruction.)
	if (idx != exitIdx && ram) {
		gsBlendResumePc = base + idx * 4 + WORD_SIZE_ARM;
		gsBlendResumeBase = base;
		gsBlendResumeKind = kind;
		gsBlendResumeBack = back;
		gsBlendResumeGen = gsIwramWriteGen;
	}
	gsBlendUnits += units;
	gsBlendSteps += steps;
	++gsBlendEntries;
	return true;
}

__attribute__((noinline)) bool gsTryBlendJump(struct ARMCore* cpu) {
	return _blendJump(cpu);
}

/* Palette fade loops the battle code copies onto the stack (0x03007Bxx-
 * 0x03007Dxx, wherever the stack is): 16 bytes at a time, save the colours
 * at r0 to r1, then scale each word of 6-bit channels and store it back at
 * r0, until r0 reaches r2. Two variants:
 *   3/4: adds rN, rN, rN, lsl #1; andne rN, ip, rN, lsr #2
 *   1/2: and rN, ip, rN, lsr #1
 * Recognised by code (ldm r0, {r3-r6}; stmia r1!, {r3-r6}; ...), run with
 * gs_native.h's exact costs, 16 bytes per step.
 */
#define GSFADECODE34_SIG 13, 0x5ACB576Eu // words, signature (gs_sig.h)

#define GSFADECODEHALF_SIG 9, 0x7D80B36Eu // words, signature (gs_sig.h)

unsigned gsFadeSteps = 0;
unsigned gsFadeDbg[6];
uint32_t gsFadeDbgAddr[2];

static bool _fadeSigAt(struct GBA* gba, uint32_t pc, int words, uint32_t sig) {
	if (!gsnIwram(pc) || (pc & 3) || (pc & (GBA_SIZE_IWRAM - 1)) > GBA_SIZE_IWRAM - (uint32_t) words * 4) {
		return false;
	}
	return gsSig32((const uint8_t*) gba->memory.iwram + (pc & (GBA_SIZE_IWRAM - 1)), words) == sig;
}

// Cycles of an LDM/STM of 4 registers to RAM (GBAFast*Multiple), with the
// instruction's prefetch and N-S.
static int32_t _fadeMultipleCost(struct GsNative* b, uint32_t address, bool load) {
	struct GBAMemory* mem = b->mem;
	int region = address >> BASE_OFFSET;
	int32_t seq = region == GBA_REGION_IWRAM ? 1 : mem->waitstatesSeq32[GBA_REGION_EWRAM] + 1;
	return b->p + b->ns + mem->waitstatesSeq32[region] - mem->waitstatesNonseq32[region] + 4 * seq + load;
}

// One 16-byte step, in two parts so a VRAM copy (its stall depends on the
// video timing) can go through mGBA's own GBAStoreMultiple:
//   1. ldm r0, {r3-r6}; stmia r1!, {r3-r6}
//   2. the scaling, stmia r0!, {r3-r6}; cmp r0, r2; bne
// Returns 0 if nothing ran, 1 after part 1 only (stopped before an event:
// the CPU continues at pc + 8), 2 after the whole step.
static int _fadeStep(struct GsNative* b, struct ARMCore* cpu, bool threeQuarters) {
	uint32_t* r = b->r;
	uint32_t src = r[0];
	uint32_t dst = r[1];
	if ((src & 3) || (dst & 3) || !gsnRam(src) || !gsnRam(src + 15)) {
		return 0;
	}
	bool dstRam = gsnRam(dst) && gsnRam(dst + 15);
	if (!dstRam && (dst >> BASE_OFFSET) != GBA_REGION_VRAM) {
		return 0;
	}
	// Both instructions of part 1 must start before the next event.
	int32_t load = _fadeMultipleCost(b, src, true);
	if (b->cycles + load >= cpu->nextEvent) {
		return 0;
	}
	gsnLoadMultiple(b, src, 3, 4);
	if (dstRam) {
		gsnStoreMultiple(b, dst, 3, 4);
		r[1] = dst + 16;
	} else {
		// As the STM handler does: cpu->cycles is the instruction's start.
		int cycles = b->p;
		cpu->cycles = b->cycles;
		r[1] = GBAStoreMultiple(cpu, dst, 0x0078, LSM_IA, &cycles);
		b->cycles += cycles + b->ns;
	}
	int32_t rest = (threeQuarters ? 8 : 4) * b->p + _fadeMultipleCost(b, src, false) + 2 * b->p + b->branch;
	if (b->cycles + rest > cpu->nextEvent) {
		return 1;
	}
	int k;
	for (k = 3; k <= 6; ++k) {
		if (threeQuarters) {
			r[k] = gsnAdds(b, r[k], r[k] << 1);
			if (!b->z) {
				r[k] = r[12] & (r[k] >> 2);
			}
			b->cycles += 2 * b->p;
		} else {
			r[k] = r[12] & (r[k] >> 1);
			b->cycles += b->p;
		}
	}
	gsnStoreMultiple(b, src, 3, 4);
	r[0] = src + 16;
	gsnSubs(b, r[0], r[2]);
	b->cycles += b->p;
	gsnBranch(b, !b->z);
	return 2;
}

// Called (arm.c) when the next instruction is "ldm r0, {r3-r6}".
__attribute__((noinline)) bool gsTryFadeJump(struct ARMCore* cpu) {
	++gsFadeDbg[0];
	if (cpu->prefetch[1] != 0xE8A10078u || !gsHleBlendEnabled) {
		return false;
	}
	uint32_t pc = cpu->gprs[ARM_PC] - WORD_SIZE_ARM;
	struct GBA* gba = (struct GBA*) cpu->master;
	bool threeQuarters;
	uint32_t exit;
	if (_fadeSigAt(gba, pc, GSFADECODEHALF_SIG)) {
		threeQuarters = false;
		exit = pc + (9 * 4);
	} else if (_fadeSigAt(gba, pc, GSFADECODE34_SIG)) {
		threeQuarters = true;
		exit = pc + (13 * 4);
	} else {
		++gsFadeDbg[1];
		return false;
	}
	if (!gsnUsable(cpu, gba)) {
		++gsFadeDbg[2];
		return false;
	}
	struct GsNative b;
	gsnBegin(&b, cpu, gba);
	unsigned steps = 0;
	uint32_t next = pc;
	while (true) {
		int done = _fadeStep(&b, cpu, threeQuarters);
		if (!done) {
			break;
		}
		++steps;
		if (done == 1) {
			next = pc + 8;
			break;
		}
		if (b.z) {
			next = exit;
			break;
		}
	}
	if (!steps) {
		++gsFadeDbg[3];
		gsFadeDbgAddr[0] = cpu->gprs[0];
		gsFadeDbgAddr[1] = cpu->gprs[1];
		return false;
	}
	gsnEnd(&b, cpu, next);
	gsFadeSteps += steps;
	return true;
}

/* The battle overlays' byte-run sprite decoder (seen at 0x03002080 and
 * 0x0300207C): bytes from r0 (words, ldm r0!, {r3}), 0 ends it (bxeq lr),
 * above 0xDF skips (byte - 0xDF) pixels, else is written at r1 (strbls,
 * r1++). Loop A checks every byte for the end; a word with no zero byte
 * (and r2, r3, r3, lsr #16; ands r2, r2, r2, lsr #8; bne) goes through
 * loop B, which doesn't. 45 instructions from loop A's head (GSRUNCODE_SIG,
 * found by code wherever the overlay put it), run one at a time: each
 * starts only when the interpreter's would (cycles < nextEvent), so it
 * stops exactly where the interpreter would, and picks up there again
 * (gsRunResumePc). It hands the bxeq lr (the end) to the interpreter, and
 * any byte store outside EWRAM/IWRAM, or a word read from elsewhere than
 * EWRAM/IWRAM/ROM.
 */
#define GSRUNCODE_SIG 45, 0x8E60DC37u // words, signature (gs_sig.h)
#define GS_RUN_B 24 // loop B's head

uint32_t gsRunResumePc = 1; // never an ARM pc
static uint32_t gsRunResumeBase;
unsigned gsRunSteps = 0;

// ands r2, r4, r3, lsr #s (C: the shifter's carry; kept for s = 0).
static inline void _runAnds(struct GsNative* b, int shift) {
	uint32_t* r = b->r;
	if (shift) {
		b->c = (r[3] >> (shift - 1)) & 1;
	}
	r[2] = r[4] & (r[3] >> shift);
	b->n = r[2] >> 31;
	b->z = !r[2];
	b->cycles += b->p;
}

// subs ip, r2, #0xDF; addhi r1, r1, ip; strbls r2, [r1], #1 -- as three
// steps (k = 0, 1, 2). False when the store isn't to plain RAM (nothing
// done then).
static inline bool _runByte(struct GsNative* b, int k) {
	uint32_t* r = b->r;
	switch (k) {
	case 0:
		r[12] = gsnSubs(b, r[2], 0xDF);
		b->cycles += b->p;
		return true;
	case 1:
		if (b->c && !b->z) {
			r[1] += r[12];
		}
		b->cycles += b->p;
		return true;
	default:
		if (!b->c || b->z) {
			if (!gsnRam(r[1])) {
				return false;
			}
			gsnStore8(b, r[1], r[2]);
			r[1] += 1;
		} else {
			b->cycles += b->p;
		}
		return true;
	}
}

// ldm r0!, {r3}: EWRAM/IWRAM through gsnLoadMultiple, ROM as
// GBALoadMultiple's LOAD_CART (code in IWRAM: no prefetch stall).
static inline bool _runLoadWord(struct GsNative* b) {
	uint32_t* r = b->r;
	uint32_t address = r[0] & ~3u;
	uint32_t region = address >> BASE_OFFSET;
	if (gsnRam(address)) {
		gsnLoadMultiple(b, address, 3, 1);
	} else if (region >= GBA_REGION_ROM0 && region <= GBA_REGION_ROM2_EX &&
	           (address & (GBA_SIZE_ROM0 - 4)) < b->mem->romSize) {
		struct GBAMemory* mem = b->mem;
		LOAD_32(r[3], address & (GBA_SIZE_ROM0 - 4), mem->rom);
		int32_t wait = mem->waitstatesSeq32[region] - mem->waitstatesNonseq32[region] + mem->waitstatesSeq32[region] + 2;
		b->cycles += b->p + b->ns + wait;
	} else {
		return false;
	}
	r[0] += 4;
	return true;
}

// From instruction idx (0-44) on; returns where it stopped (always before
// an instruction it didn't run).
static int _runSteps(struct GsNative* b, struct ARMCore* cpu, int idx) {
	uint32_t* r = b->r;
	while (b->cycles < cpu->nextEvent) {
		if (idx < GS_RUN_B) {
			int k = idx % 5;
			if (idx == 20) {
				if (!_runLoadWord(b)) {
					return idx;
				}
			} else if (idx == 21) {
				r[2] = r[3] & (r[3] >> 16);
				b->cycles += b->p;
			} else if (idx == 22) {
				b->c = (r[2] >> 7) & 1;
				r[2] &= r[2] >> 8;
				b->n = r[2] >> 31;
				b->z = !r[2];
				b->cycles += b->p;
			} else if (idx == 23) {
				gsnBranch(b, b->z); // beq loop A
				idx = b->z ? 0 : GS_RUN_B;
				continue;
			} else if (k == 0) {
				_runAnds(b, (idx / 5) * 8);
			} else if (k == 1) {
				if (b->z) {
					return idx; // bxeq lr: the end, to the interpreter
				}
				b->cycles += b->p;
			} else if (!_runByte(b, k - 2)) {
				return idx;
			}
			++idx;
			continue;
		}
		int j = idx - GS_RUN_B;
		if (j < 16) {
			int k = j & 3;
			if (k == 0) {
				_runAnds(b, (j >> 2) * 8);
			} else if (!_runByte(b, k - 1)) {
				return idx;
			}
			++idx;
		} else if (j == 16) {
			if (!_runLoadWord(b)) {
				return idx;
			}
			++idx;
		} else if (j == 17) {
			r[2] = r[3] & (r[3] >> 16);
			b->cycles += b->p;
			++idx;
		} else if (j == 18) {
			b->c = (r[2] >> 7) & 1;
			r[2] &= r[2] >> 8;
			b->n = r[2] >> 31;
			b->z = !r[2];
			b->cycles += b->p;
			++idx;
		} else if (j == 19) {
			gsnBranch(b, !b->z); // bne loop B
			idx = !b->z ? GS_RUN_B : idx + 1;
		} else {
			gsnBranch(b, true); // b loop A
			idx = 0;
		}
	}
	return idx;
}

// Called (arm.c) when the next instruction is "ands r2, r4, r3" (either
// loop's head) or at gsRunResumePc.
__attribute__((noinline)) bool gsTryRunJump(struct ARMCore* cpu) {
	if (!gsHleBlendEnabled) {
		return false;
	}
	uint32_t pc = cpu->gprs[ARM_PC] - WORD_SIZE_ARM;
	struct GBA* gba = (struct GBA*) cpu->master;
	uint32_t base;
	if (pc == gsRunResumePc) {
		base = gsRunResumeBase;
	} else if (_fadeSigAt(gba, pc, GSRUNCODE_SIG)) {
		base = pc;
	} else if (_fadeSigAt(gba, pc - GS_RUN_B * 4, GSRUNCODE_SIG)) {
		base = pc - GS_RUN_B * 4;
	} else {
		return false;
	}
	gsRunResumePc = 1;
	if (!_fadeSigAt(gba, base, GSRUNCODE_SIG) || !gsnUsable(cpu, gba)) {
		return false;
	}
	struct GsNative b;
	gsnBegin(&b, cpu, gba);
	int start = (pc - base) >> 2;
	int32_t before = b.cycles;
	int idx = _runSteps(&b, cpu, start);
	if (b.cycles == before) {
		return false;
	}
	uint32_t next = base + idx * 4;
	gsnEnd(&b, cpu, next);
	if (b.cycles >= cpu->nextEvent) {
		gsRunResumePc = next;
		gsRunResumeBase = base;
	}
	++gsRunSteps;
	return true;
}
