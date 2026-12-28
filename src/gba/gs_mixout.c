/* Native paths for two always-resident Golden Sun IWRAM ARM routines that
 * the exact instruction profile (gs_codeprof.c, slot 6 test) showed as ~17%
 * of everything still interpreted, on the map and in battle alike:
 *
 *  - 0x03000B78: the sound mixer's output stage, 88 times a frame (352
 *    samples, 4 per pass). Packs the 4 mix words at r0 into the 8-bit PCM
 *    buffers ([r5] and [r5 + 0x630]), then seeds the next frame's mix
 *    buffer with the echo of the old PCM samples (x >> 18 + old >> 19,
 *    +40 when negative) and stores it back at r0. A pass whose mix words
 *    need clipping (any (w ^ w << 1) & 0x80008000) is left to the game's
 *    own clipping path.
 *  - 0x030001E8: the integer square root loop (r0 = isqrt(r1), 8 rounds of
 *    two trial squares).
 *
 * Later additions further down, each with its own comment: the mixer's
 * inner loops, the library's division core, matrix transforms and byte
 * decoder, and two IWRAM overlay loops (sprite list scan, tile copy).
 *
 * Same rules as gs_blend.c: exact registers, flags, memory order and cycle
 * counts (gs_native.h), a pass only runs when its worst case ends before
 * the next event, and the code is checked word for word first.
 */
#include "gs_native.h"

#include <string.h>

#include "gs_sig.h"

#define GS_MIXOUT_PC 0x03000B78u
#define GS_MIXOUT_EXIT 0x03000C7Cu
#define GS_MIXCLIP_PC 0x03000AECu
#define GS_MIXOUT_LITERAL 0x03000B5Cu // "str lr, [pc]" target, data
#define GS_MIXLOOP_PC 0x03000920u
#define GS_MIXLOOP_EXIT 0x0300096Cu
#define GS2_MIXLOOP_PC 0x03000B48u
#define GS_ISQRT_PC 0x030001E8u
#define GS_ISQRT_EXIT 0x03000210u
// The Lost Age's copy of the same loop (its ARM_PC range is the generated
// native's chunk 0x030002D4, the bx pc veneer in front of it).
#define GS2_ISQRT_PC 0x030002E8u


// 0x03000AEC-0x03000B58: the clipping subroutine and the per-word calls.



#ifdef GS_NO_BLEND_HLE
bool gsHleMixOutEnabled = false;
#else
bool gsHleMixOutEnabled = true;
#endif
unsigned gsMixOutPasses = 0;
unsigned gsIsqrtRounds = 0;
unsigned gsMixLoopSamples = 0;
unsigned gsMixClipPasses = 0;
// The mixing loop (_mixLoopSteps): [5] entries in all, [6] of them inside
// the loop (resuming); [0] not usable / code differs; stops by reason: [1]
// mix word not RAM, [2] sample ends (blle), [3] sample byte unreadable, [4]
// the next event.
unsigned gsMixLoopFail[7];
static int gsMixLoopWhy;
// Output passes run (partly) one instruction at a time (_mixOutSteps).
unsigned gsMixOutStepRuns = 0;

// The `n` IWRAM words at `pc` hash to `hash` (gs_sig.h).
#define GS_SIG(N, HASH) (N), (HASH)
static bool _sigAt(struct GBA* gba, uint32_t pc, int n, uint32_t hash) {
	return gsSig32((const uint8_t*) gba->memory.iwram + (pc & (GBA_SIZE_IWRAM - 1)), n) == hash;
}

static inline uint32_t _asr(uint32_t value, int shift) {
	return (uint32_t) ((int32_t) value >> shift);
}

// One echo step of the output pass for mix word x (two 16-bit halves) with
// the old samples' bytes at the top of fp / ip.
static inline uint32_t _echo(struct GsNative* b, uint32_t x, uint32_t fp, uint32_t ip) {
	// asrs r6, x, #18; adds r6, r6, fp, asr #19; addmi r6, r6, #40;
	// ror x, x, #16; asrs r7, x, #18; adds r7, r7, ip, asr #19;
	// addmi r7, r7, #40; adds x, r7, r6, lsl #16
	uint32_t* r = b->r;
	r[6] = gsnAdds(b, _asr(x, 18), _asr(fp, 19));
	if (b->n) {
		r[6] += 40;
	}
	x = ROR(x, 16);
	r[7] = gsnAdds(b, _asr(x, 18), _asr(ip, 19));
	if (b->n) {
		r[7] += 40;
	}
	b->cycles += 8 * b->p;
	return gsnAdds(b, r[7], r[6] << 16);
}

// The clipping subroutine at 0x03000AEC on r6 (two 16-bit halves of a mix
// word whose top bits overflowed), returning with bx lr; the bl's own cost
// is counted by the caller.
static void _mixClip(struct GsNative* b) {
	uint32_t* r = b->r;
	// ror r7, r6, #16; adds r7, r7, r7; bvc 1f; orr r6, r6, #0x4000;
	// bic r6, r6, #0x3FC0; submi r6, r6, #0x40
	r[7] = ROR(r[6], 16);
	r[7] = gsnAdds(b, r[7], r[7]);
	b->cycles += 2 * b->p;
	gsnBranch(b, !b->v);
	if (b->v) {
		r[6] |= 0x4000;
		r[6] &= ~0x3FC0u;
		if (b->n) {
			r[6] -= 0x40;
		}
		b->cycles += 3 * b->p;
	}
	// 1: adds r7, r6, r6; bxvc lr; orr r6, r6, #0x40000000;
	// bic r6, r6, #0x3FC00000; submi r6, r6, #0x400000; bx lr
	r[7] = gsnAdds(b, r[6], r[6]);
	b->cycles += b->p;
	if (!b->v) {
		b->cycles += b->p + b->branch;
		return;
	}
	b->cycles += b->p;
	r[6] |= 0x40000000;
	r[6] &= ~0x3FC00000u;
	if (b->n) {
		r[6] -= 0x400000;
	}
	b->cycles += 3 * b->p + b->p + b->branch;
}

static bool _mixOutPass(struct GsNative* b) {
	uint32_t* r = b->r;
	uint32_t mix = r[0];
	uint32_t pcm = r[5];
	if (!gsnIwram(mix) || (mix & 3) || (mix & (GBA_SIZE_IWRAM - 1)) > GBA_SIZE_IWRAM - 16 || !gsnRam(pcm) || !gsnRam(pcm + 0x633)) {
		return false;
	}
	// ldm r0, {r1-r4}; up to 4x (eor r6, rN, rN, lsl #1; ands r6, r6, lr)
	// (eoreq/andseq once one is nonzero; C and V kept: register operand,
	// no shift); bne to the clipping path at 0x03000B1C if one was.
	gsnLoadMultiple(b, mix, 1, 4);
	int i;
	for (i = 1; i <= 4; ++i) {
		r[6] = (r[i] ^ (r[i] << 1)) & r[14];
		if (r[6]) {
			break;
		}
	}
	b->n = r[6] >> 31;
	b->z = !r[6];
	b->cycles += 8 * b->p;
	gsnBranch(b, !b->z);
	if (!b->z) {
		++gsMixClipPasses;
		// mov r6, rN; bl 0x03000AEC; mov rN, r6 for each word, then
		// mov lr, #0x80000000; orr lr, lr, lr, lsr #16; str lr, [pc]
		// (0x03000B5C); b 0x03000BA0
		for (i = 1; i <= 4; ++i) {
			b->cycles += b->p + b->p + b->branch;
			r[6] = r[i];
			_mixClip(b);
			r[i] = r[6];
			b->cycles += b->p;
		}
		r[14] = 0x80008000u;
		b->cycles += 2 * b->p;
		gsnStore32(b, GS_MIXOUT_LITERAL, r[14]);
		b->cycles += b->p + b->branch;
	}

	// Pack to 8-bit PCM: high bytes of each half, two buffers.
	uint32_t sl = r[10];
	r[6] = r[8] & ROR(r[1], 15);
	r[7] = r[8] & ROR(r[2], 15);
	r[6] = r[7] | (r[6] >> 8);
	r[11] = r[8] & ROR(r[3], 15);
	r[7] = r[8] & ROR(r[4], 15);
	r[7] |= r[11] >> 8;
	r[11] = r[6] & ~_asr(sl, 15);
	r[11] |= r[7] << 16;
	r[7] &= _asr(sl, 15);
	r[7] |= r[6] >> 16;
	b->cycles += 10 * b->p;
	r[12] = gsnLoad32(b, pcm + 0x630);
	gsnStore32(b, pcm + 0x630, r[11]);
	r[11] = gsnLoad32(b, pcm);
	gsnStore32(b, pcm, r[7]);
	r[5] = pcm + 4;

	// Echo of the old samples into the next mix (r4, r2, r3, r1 in turn).
	r[4] = _echo(b, r[4], r[11], r[12]);
	r[11] = ROR(r[11], 16);
	r[12] = ROR(r[12], 16);
	r[2] = _echo(b, r[2], r[11], r[12]);
	r[11] = ROR(r[11], 8);
	r[12] = ROR(r[12], 8);
	r[3] = _echo(b, r[3], r[11], r[12]);
	r[11] = ROR(r[11], 16);
	r[12] = ROR(r[12], 16);
	r[1] = _echo(b, r[1], r[11], r[12]);
	b->cycles += 6 * b->p;

	// stmia r0!, {r1-r4}; subs r9, r9, #4; bgt
	gsnStoreMultiple(b, mix, 1, 4);
	r[0] = mix + 16;
	r[9] = gsnSubs(b, r[9], 4);
	b->cycles += b->p;
	gsnBranch(b, gsnGt(b));
	return true;
}

/* The output pass one instruction at a time (idx 0-64 = 0x03000B78 + 4 *
 * idx), for the passes that don't fit before the next event as a whole
 * (most of them in a battle's effects: an event every ~200 cycles): each
 * instruction starts only if the interpreter's would (cycles < nextEvent),
 * so it stops exactly where the interpreter would stop, and is entered
 * again at any instruction of the pass (arm.c checks the PC range).
 * Returns the index it stopped at (event), 65 after the closing bgt
 * (gsnGt tells whether it loops), or -1 after the bne to the clipping path
 * (left to the interpreter, at 0x03000B1C).
 */
#define GS_MIXOUT_CLIP_BRANCH 0x03000B1Cu

static inline void _asrsFlags(struct GsNative* b, uint32_t m, int shift, uint32_t* d) {
	*d = _asr(m, shift);
	b->n = *d >> 31;
	b->z = !*d;
	b->c = (m >> (shift - 1)) & 1;
}

static int _mixOutSteps(struct GsNative* b, struct ARMCore* cpu, int idx) {
	uint32_t* r = b->r;
	int32_t p = b->p;
#define GS_STEP(I) \
	case I: \
		if (b->cycles >= cpu->nextEvent) { \
			return I; \
		}
// One echo: asrs r6, X, #18; adds r6, r6, fp, asr #19; addmi r6, r6, #40;
// ror X, X, #16; asrs r7, X, #18; adds r7, r7, ip, asr #19;
// addmi r7, r7, #40; adds X, r7, r6, lsl #16
#define GS_ECHO(I, X) \
	GS_STEP(I) _asrsFlags(b, r[X], 18, &r[6]); b->cycles += p; \
	GS_STEP(I + 1) r[6] = gsnAdds(b, r[6], _asr(r[11], 19)); b->cycles += p; \
	GS_STEP(I + 2) if (b->n) { r[6] += 40; } b->cycles += p; \
	GS_STEP(I + 3) r[X] = ROR(r[X], 16); b->cycles += p; \
	GS_STEP(I + 4) _asrsFlags(b, r[X], 18, &r[7]); b->cycles += p; \
	GS_STEP(I + 5) r[7] = gsnAdds(b, r[7], _asr(r[12], 19)); b->cycles += p; \
	GS_STEP(I + 6) if (b->n) { r[7] += 40; } b->cycles += p; \
	GS_STEP(I + 7) r[X] = gsnAdds(b, r[7], r[6] << 16); b->cycles += p;
	switch (idx) {
	GS_STEP(0) gsnLoadMultiple(b, r[0], 1, 4); // ldm r0, {r1-r4}
	GS_STEP(1) r[6] = r[1] ^ (r[1] << 1); b->cycles += p; // eor r6, r1, r1, lsl #1
	// ands r6, r6, lr (C, V kept); then eoreq / andseq for r2-r4
	GS_STEP(2) r[6] &= r[14]; b->n = r[6] >> 31; b->z = !r[6]; b->cycles += p;
	GS_STEP(3) if (b->z) { r[6] = r[2] ^ (r[2] << 1); } b->cycles += p;
	GS_STEP(4) if (b->z) { r[6] &= r[14]; b->n = r[6] >> 31; b->z = !r[6]; } b->cycles += p;
	GS_STEP(5) if (b->z) { r[6] = r[3] ^ (r[3] << 1); } b->cycles += p;
	GS_STEP(6) if (b->z) { r[6] &= r[14]; b->n = r[6] >> 31; b->z = !r[6]; } b->cycles += p;
	GS_STEP(7) if (b->z) { r[6] = r[4] ^ (r[4] << 1); } b->cycles += p;
	GS_STEP(8) if (b->z) { r[6] &= r[14]; b->n = r[6] >> 31; b->z = !r[6]; } b->cycles += p;
	GS_STEP(9) // bne 0x03000B1C
		gsnBranch(b, !b->z);
		if (!b->z) {
			return -1;
		}
	GS_STEP(10) r[6] = r[8] & ROR(r[1], 15); b->cycles += p; // and r6, r8, r1, ror #15
	GS_STEP(11) r[7] = r[8] & ROR(r[2], 15); b->cycles += p; // and r7, r8, r2, ror #15
	GS_STEP(12) r[6] = r[7] | (r[6] >> 8); b->cycles += p; // orr r6, r7, r6, lsr #8
	GS_STEP(13) r[11] = r[8] & ROR(r[3], 15); b->cycles += p; // and fp, r8, r3, ror #15
	GS_STEP(14) r[7] = r[8] & ROR(r[4], 15); b->cycles += p; // and r7, r8, r4, ror #15
	GS_STEP(15) r[7] |= r[11] >> 8; b->cycles += p; // orr r7, r7, fp, lsr #8
	GS_STEP(16) r[11] = r[6] & ~_asr(r[10], 15); b->cycles += p; // bic fp, r6, sl, asr #15
	GS_STEP(17) r[11] |= r[7] << 16; b->cycles += p; // orr fp, fp, r7, lsl #16
	GS_STEP(18) r[7] &= _asr(r[10], 15); b->cycles += p; // and r7, r7, sl, asr #15
	GS_STEP(19) r[7] |= r[6] >> 16; b->cycles += p; // orr r7, r7, r6, lsr #16
	GS_STEP(20) r[12] = gsnLoad32(b, r[5] + 0x630); // ldr ip, [r5, #0x630]
	GS_STEP(21) gsnStore32(b, r[5] + 0x630, r[11]); // str fp, [r5, #0x630]
	GS_STEP(22) r[11] = gsnLoad32(b, r[5]); // ldr fp, [r5]
	GS_STEP(23) gsnStore32(b, r[5], r[7]); r[5] += 4; // str r7, [r5], #4
	GS_ECHO(24, 4)
	GS_STEP(32) r[11] = ROR(r[11], 16); b->cycles += p;
	GS_STEP(33) r[12] = ROR(r[12], 16); b->cycles += p;
	GS_ECHO(34, 2)
	GS_STEP(42) r[11] = ROR(r[11], 8); b->cycles += p;
	GS_STEP(43) r[12] = ROR(r[12], 8); b->cycles += p;
	GS_ECHO(44, 3)
	GS_STEP(52) r[11] = ROR(r[11], 16); b->cycles += p;
	GS_STEP(53) r[12] = ROR(r[12], 16); b->cycles += p;
	GS_ECHO(54, 1)
	GS_STEP(62) gsnStoreMultiple(b, r[0], 1, 4); r[0] += 16; // stmia r0!, {r1-r4}
	GS_STEP(63) r[9] = gsnSubs(b, r[9], 4); b->cycles += p; // subs r9, r9, #4
	GS_STEP(64) gsnBranch(b, gsnGt(b)); // bgt 0x03000B78
		return 65;
	default:
		return idx;
	}
#undef GS_ECHO
#undef GS_STEP
}

// Exact cycles of the next pass (the addresses are known up front; the
// final branch counted as taken).
static int32_t _mixOutCost(struct GsNative* b) {
	struct GBAMemory* mem = b->mem;
	int region = b->r[0] >> BASE_OFFSET;
	int32_t seq = region == GBA_REGION_IWRAM ? 1 : mem->waitstatesSeq32[GBA_REGION_EWRAM] + 1;
	int32_t multiple = mem->waitstatesSeq32[region] - mem->waitstatesNonseq32[region] + 4 * seq;
	int32_t pcmWait = gsnIwram(b->r[5]) ? 0 : b->ew32;
	int32_t cost = 65 * b->p + 6 * b->ns + b->branch + 2 * multiple + 1 + 2 * (2 + pcmWait) + 2 * (1 + pcmWait);
	// Plus, when a word needs clipping, the worst case of that path: 4x (mov,
	// bl, 11 instructions with two branches, mov) + mov, orr, str, b, and
	// the taken bne.
	uint32_t mix = b->r[0];
	if (gsnIwram(mix) && !(mix & 3) && (mix & (GBA_SIZE_IWRAM - 1)) <= GBA_SIZE_IWRAM - 16) {
		const uint8_t* src = (const uint8_t*) mem->iwram + (mix & (GBA_SIZE_IWRAM - 1));
		int i;
		for (i = 0; i < 4; ++i) {
			uint32_t w;
			LOAD_32(w, i * 4, src);
			if ((w ^ (w << 1)) & b->r[14]) {
				cost += 4 * (14 * b->p + 3 * b->branch) + 4 * b->p + b->ns + 1 + 2 * b->branch;
				break;
			}
		}
	}
	return cost;
}

// One round of the square root loop (r0 grows by r2, then by r2 >> 1).
static void _isqrtRound(struct GsNative* b) {
	uint32_t* r = b->r;
	// add r0, r0, r2; mul r3, r0, r0; cmp r3, r1; subhi r0, r0, r2
	r[0] += r[2];
	r[3] = gsnMul(b, r[0], r[0]);
	gsnSubs(b, r[3], r[1]);
	if (b->c && !b->z) {
		r[0] -= r[2];
	}
	// add r0, r0, r2, lsr #1; mul r3, r0, r0; cmp r3, r1; subhi r0, r0, r2, lsr #1
	r[0] += r[2] >> 1;
	r[3] = gsnMul(b, r[0], r[0]);
	gsnSubs(b, r[3], r[1]);
	if (b->c && !b->z) {
		r[0] -= r[2] >> 1;
	}
	// lsrs r2, r2, #2 (C = bit 1, V kept); bne
	b->c = (r[2] >> 1) & 1;
	r[2] >>= 2;
	b->n = false;
	b->z = !r[2];
	b->cycles += 7 * b->p;
	gsnBranch(b, !b->z);
}

/* The channel mixing loop at 0x03000920 (The Lost Age: 0x03000B48) one
 * instruction at a time, idx 0-18 = base + 4 * idx: linear interpolation
 * between s0 = r6 and s0 + ip, fraction r7 bits 0-22, step r4, volume fp,
 * added into the mix word at r5 - r8 * 4. Each instruction starts only if
 * the interpreter's would (cycles < nextEvent), so a run stops exactly where
 * the interpreter would, and is entered again at any instruction (arm.c
 * checks the PC range). Whole samples only, as before, left every sample
 * that didn't fit before the next event to the interpreter: over half the
 * entries on the Old 3DS (2026-11-17). Also stops, for the interpreter, at
 * an access that isn't plain memory / ROM and at the blle into the game's
 * sample end handling (0x0300097C) when taken. Returns the index it stopped
 * at, or 19 when the loop ended (r8 reached 0: through the bgt).
 */
static int _mixLoopSteps(struct GsNative* b, struct ARMCore* cpu, int idx) {
	uint32_t* r = b->r;
	int32_t p = b->p;
#define GS_STEP(I) \
	case I: \
		if (b->cycles >= cpu->nextEvent) { \
			gsMixLoopWhy = 4; \
			return I; \
		}
	for (;;) {
		switch (idx) {
		GS_STEP(0) r[9] = gsnMul(b, r[7], r[12]); // mul r9, r7, ip
		GS_STEP(1) r[9] = _asr(r[9], 22); b->cycles += p; // asr r9, r9, #22
		GS_STEP(2) r[9] = gsnAdds(b, r[9], r[6] << 1); b->cycles += p; // adds r9, r9, r6, lsl #1
		GS_STEP(3) // ldrne r0, [r5, -r8, lsl #2]
			if (!b->z) {
				uint32_t a = r[5] - (r[8] << 2);
				if (!gsnRam(a)) {
					gsMixLoopWhy = 1;
					return 3;
				}
				r[0] = gsnLoad32(b, a);
			} else {
				b->cycles += p;
			}
		GS_STEP(4) // mlane r0, fp, r9, r0
			if (!b->z) {
				r[0] = gsnMla(b, r[11], r[9], r[0]);
			} else {
				b->cycles += p;
			}
		GS_STEP(5) // strne r0, [r5, -r8, lsl #2]
			if (!b->z) {
				uint32_t a = r[5] - (r[8] << 2);
				if (!gsnRam(a)) {
					gsMixLoopWhy = 1;
					return 5;
				}
				gsnStore32(b, a, r[0]);
			} else {
				b->cycles += p;
			}
		GS_STEP(6) r[7] += r[4]; b->cycles += p; // add r7, r7, r4
		GS_STEP(7) // lsrs r9, r7, #23 (C = bit 22, V kept)
			r[9] = r[7] >> 23;
			b->n = false;
			b->z = !r[9];
			b->c = (r[7] >> 22) & 1;
			b->cycles += p;
		GS_STEP(8) // beq 0x03000964 (the subs r8)
			gsnBranch(b, b->z);
			if (b->z) {
				idx = 17;
				continue;
			}
		GS_STEP(9) r[2] = gsnSubs(b, r[2], r[7] >> 23); b->cycles += p; // subs r2, r2, r7, lsr #23
		GS_STEP(10) // blle 0x0300097C: taken, it's the interpreter's
			if (b->z || b->n != b->v) {
				gsMixLoopWhy = 2;
				return 10;
			}
			b->cycles += p;
		GS_STEP(11) r[9] = gsnSubs(b, r[9], 1); b->cycles += p; // subs r9, r9, #1
		GS_STEP(12) // addeq r6, ip, r6
			if (b->z) {
				r[6] = r[12] + r[6];
			}
			b->cycles += p;
		GS_STEP(13) // ldrsbne r6, [r3, r9]!
			if (!b->z) {
				uint32_t a = r[3] + r[9];
				if (!gsnReadable8(b, a)) {
					gsMixLoopWhy = 3;
					return 13;
				}
				r[3] = a;
				r[6] = (uint32_t) (int8_t) gsnLoad8Any(b, a);
			} else {
				b->cycles += p;
			}
		GS_STEP(14) // ldrsb ip, [r3, #1]!
			if (!gsnReadable8(b, r[3] + 1)) {
				gsMixLoopWhy = 3;
				return 14;
			}
			r[3] += 1;
			r[12] = (uint32_t) (int8_t) gsnLoad8Any(b, r[3]);
		GS_STEP(15) r[12] -= r[6]; b->cycles += p; // sub ip, ip, r6
		GS_STEP(16) r[7] &= ~0x3F800000u; b->cycles += p; // bic r7, r7, #0x3F800000
		GS_STEP(17) r[8] = gsnSubs(b, r[8], 1); b->cycles += p; // subs r8, r8, #1
		GS_STEP(18) // bgt 0x03000920
			++gsMixLoopSamples;
			if (!gsnGt(b)) {
				gsnBranch(b, false);
				return 19;
			}
			gsnBranch(b, true);
			idx = 0;
			continue;
		default:
			return idx;
		}
	}
#undef GS_STEP
}

/* The Lost Age's channel mixing loop, 8 samples a pass (0x030009A4-
 * 0x03000AD8, back to the ldm while r8 > 0): linear interpolation of s0 =
 * r6 and s0 + ip at fraction r7 (bits 0-22), step r4, volume fp, added into
 * four mix words at a time (ldm / stmia r5). Before the loop the game copies
 * one of three 6-word sequences from 0x03000AFC into all eight sample slots,
 * by the pitch (r4 below 1.0, below 2.0, from 2.0 on); the slots are read and
 * checked each time. Runs whole passes while the worst case ends before the
 * next event, the sample bytes (ROM or RAM) and the mix words are plain
 * memory; stops at the loop head or past its end, as the interpreter would.
 */
#define GS2_MIX8_PC 0x030009A4u
#define GS2_MIX8_EXIT 0x03000ADCu
unsigned gs2Mix8Passes = 0;
// Calls, then refusals: [1] PC / disabled / r2, [2] code, [3] first pass.
unsigned gs2Mix8Dbg[4];
uint32_t gs2Mix8SeenOp;

static const uint32_t gs2Mix8Var[3][6] = {
	{ 0xE1A09B49, 0xE0999086, 0xE0977004, 0x508C6006, 0x51F3C0D1, 0x505CC006 },
	{ 0xE0969BC9, 0xE08C6006, 0xE0977004, 0x51F360D1, 0xE1F3C0D1, 0xE05CC006 },
	{ 0xE0969BC9, 0xE0877004, 0xE0833BA7, 0xE1D360D0, 0xE1F3C0D1, 0xE05CC006 },
};

// Which sequence all eight slots hold, -1 if the loop isn't as expected.
static int _gs2Mix8Variant(struct GBA* gba) {
	const uint32_t* iw = (const uint32_t*) gba->memory.iwram;
	if (iw[0x9A4 >> 2] != 0xE8954403u || iw[0xA38 >> 2] != 0xE8A54403u || iw[0xA3C >> 2] != 0xE8954403u ||
	    iw[0xAD0 >> 2] != 0xE8A54403u || iw[0xAD4 >> 2] != 0xE2588008u || iw[0xAD8 >> 2] != 0xCAFFFFB1u) {
		return -1;
	}
	static const uint32_t mla[4] = { 0x1020099Bu, 0x1021199Bu, 0x102AA99Bu, 0x102EE99Bu };
	int v = -1;
	int k;
	for (k = 0; k < 8; ++k) {
		const uint32_t* s = &iw[(k < 4 ? 0x9A8 + k * 0x24 : 0xA40 + (k - 4) * 0x24) >> 2];
		if (s[0] != (k ? 0x10090C97u : 0xE0090C97u) || s[3] != mla[k & 3] || s[8] != 0xE1C770C2u) {
			return -1;
		}
		if (v < 0) {
			for (v = 0; v < 3; ++v) {
				const uint32_t* w = gs2Mix8Var[v];
				if (s[1] == w[0] && s[2] == w[1] && s[4] == w[2] && s[5] == w[3] && s[6] == w[4] && s[7] == w[5]) {
					break;
				}
			}
			if (v == 3) {
				return -1;
			}
		} else {
			const uint32_t* w = gs2Mix8Var[v];
			if (s[1] != w[0] || s[2] != w[1] || s[4] != w[2] || s[5] != w[3] || s[6] != w[4] || s[7] != w[5]) {
				return -1;
			}
		}
	}
	return v;
}

// One sample slot: mul(ne), two patched words, mlane into *acc, four
// patched words, bic r7, r7, r2, asr #1 (r2 = 0xFF000000).
static inline void _gs2Mix8Sample(struct GsNative* b, int v, bool first, uint32_t* acc) {
	uint32_t* r = b->r;
	if (first || !b->z) {
		r[9] = gsnMul(b, r[7], r[12]);
	} else {
		b->cycles += b->p;
	}
	if (v == 0) {
		// asr r9, r9, #22; adds r9, r9, r6, lsl #1
		r[9] = (uint32_t) ((int32_t) r[9] >> 22);
		r[9] = gsnAdds(b, r[9], r[6] << 1);
	} else {
		// adds r9, r6, r9, asr #23; then add r6, ip, r6 / add r7, r7, r4
		r[9] = gsnAdds(b, r[6], (uint32_t) ((int32_t) r[9] >> 23));
		if (v == 1) {
			r[6] = r[12] + r[6];
		} else {
			r[7] += r[4];
		}
	}
	b->cycles += 2 * b->p;
	if (!b->z) {
		*acc = gsnMla(b, r[11], r[9], *acc);
	} else {
		b->cycles += b->p;
	}
	switch (v) {
	case 0:
		// adds r7, r7, r4; addpl r6, ip, r6; ldrsbpl ip, [r3, #1]!; subspl ip, ip, r6
		r[7] = gsnAdds(b, r[7], r[4]);
		b->cycles += b->p;
		if (!b->n) {
			r[6] = r[12] + r[6];
			b->cycles += b->p;
			r[3] += 1;
			r[12] = (uint32_t) (int8_t) gsnLoad8Any(b, r[3]);
			r[12] = gsnSubs(b, r[12], r[6]);
			b->cycles += b->p;
		} else {
			b->cycles += 3 * b->p;
		}
		break;
	case 1:
		// adds r7, r7, r4; ldrsbpl r6, [r3, #1]!; ldrsb ip, [r3, #1]!; subs ip, ip, r6
		r[7] = gsnAdds(b, r[7], r[4]);
		b->cycles += b->p;
		if (!b->n) {
			r[3] += 1;
			r[6] = (uint32_t) (int8_t) gsnLoad8Any(b, r[3]);
		} else {
			b->cycles += b->p;
		}
		r[3] += 1;
		r[12] = (uint32_t) (int8_t) gsnLoad8Any(b, r[3]);
		r[12] = gsnSubs(b, r[12], r[6]);
		b->cycles += b->p;
		break;
	default:
		// add r3, r3, r7, lsr #23; ldrsb r6, [r3]; ldrsb ip, [r3, #1]!; subs ip, ip, r6
		r[3] += r[7] >> 23;
		b->cycles += b->p;
		r[6] = (uint32_t) (int8_t) gsnLoad8Any(b, r[3]);
		r[3] += 1;
		r[12] = (uint32_t) (int8_t) gsnLoad8Any(b, r[3]);
		r[12] = gsnSubs(b, r[12], r[6]);
		b->cycles += b->p;
		break;
	}
	r[7] &= 0x007FFFFFu;
	b->cycles += b->p;
}

// The loop as 13 steps, by where each starts: the head's ldm, samples 0-3,
// stmia, ldm, samples 4-7, stmia, subs + bgt. A run may start and stop at
// any of them (the interpreter carries on from there after an event).
static const uint16_t gs2Mix8StepPc[13] = {
	0x9A4, 0x9A8, 0x9CC, 0x9F0, 0xA14, 0xA38, 0xA3C, 0xA40, 0xA64, 0xA88, 0xAAC, 0xAD0, 0xAD4,
};

static int _gs2Mix8Step(uint32_t pc) {
	int i;
	for (i = 0; i < 13; ++i) {
		if (pc == 0x03000000u + gs2Mix8StepPc[i]) {
			return i;
		}
	}
	return -1;
}

// Whether four mix words at r5 are plain memory.
static bool _gs2Mix8WordsOk(struct GsNative* b) {
	uint32_t mix = b->r[5];
	return !(mix & 3) && gsnRam(mix) && (mix >> BASE_OFFSET) == ((mix + 15) >> BASE_OFFSET);
}

// The worst case of a step, 0 if it can't run natively from here (memory).
static int32_t _gs2Mix8StepMax(struct GsNative* b, int v, int step) {
	uint32_t* r = b->r;
	switch (step) {
	case 0:
	case 5:
	case 6:
	case 11:
		return _gs2Mix8WordsOk(b) ? b->p + b->ns + 2 + 4 * (2 + b->ew32) : 0;
	case 12:
		return 2 * b->p + b->branch;
	default: {
		// Furthest sample byte this sample can read: one ahead below 1.0, two
		// below 2.0, else the whole step plus one.
		uint64_t adv = 2;
		if (v == 2) {
			uint64_t frac = r[7] > 0x7FFFFFu ? r[7] : 0x7FFFFFu;
			adv = ((frac + r[4]) >> 23) + 1;
			if (adv > 0x10000) {
				return 0;
			}
		}
		uint32_t first = r[3];
		uint32_t last = r[3] + (uint32_t) adv;
		if (last < first || (first >> BASE_OFFSET) != (last >> BASE_OFFSET) || !gsnReadable8(b, first) ||
		    !gsnReadable8(b, last)) {
			return 0;
		}
		int32_t load = b->p + b->ns + gsnLoad8Wait(b, first);
		return 9 * b->p + 9 + 4 * b->ns + 2 * load;
	}
	}
}

// The same steps with everything in locals, for as long as each surely ends by
// the event and its memory is plain; one copy per variant. Returns the step it
// stopped at, 13 once the loop has ended.
static inline __attribute__((always_inline)) int _gs2Mix8Run(struct GsNative* b, const int v, int step, const int32_t ne, unsigned* steps) {
	uint32_t* const r = b->r;
	if (b->p != 1 || b->ns || b->branch != 2 || !gsnRam(r[5]) || (r[5] & 3) || !gsnReadable8(b, r[3])) {
		return step;
	}
	// The samples' bytes, by pointer, and how far one step may read.
	const uint32_t fromAt = r[3];
	const int8_t* from;
	const int8_t* fromEnd;
	if (gsnRam(fromAt)) {
		const bool iw = gsnIwram(fromAt);
		const uint32_t size = iw ? GBA_SIZE_IWRAM : GBA_SIZE_EWRAM;
		fromEnd = (const int8_t*) (iw ? b->mem->iwram : b->mem->wram) + size;
		from = fromEnd - size + (fromAt & (size - 1));
	} else {
		// (Up to the region's end: another may have other waits.)
		const uint32_t at = fromAt & (GBA_SIZE_ROM0 - 1);
		uint32_t end = (at | 0x00FFFFFF) + 1;
		if (end > b->mem->romSize) {
			end = b->mem->romSize;
		}
		from = (const int8_t*) b->mem->rom + at;
		fromEnd = (const int8_t*) b->mem->rom + end;
	}
	const int8_t* const fromStart = from;
	uint32_t reach = 2;
	if (v == 2) {
		reach = (((uint64_t) (r[7] > 0x7FFFFFu ? r[7] : 0x7FFFFFu) + r[4]) >> 23) + 1;
	}
	if ((uint32_t) (fromEnd - from) <= reach) {
		return step;
	}
	fromEnd -= reach;
	const bool iw = gsnIwram(r[5]);
	uint8_t* const mix = iw ? (uint8_t*) b->mem->iwram : (uint8_t*) b->mem->wram;
	const uint32_t mixMask = (iw ? GBA_SIZE_IWRAM : GBA_SIZE_EWRAM) - 1;
	uint32_t at = r[5] & mixMask;
	const int32_t load = 1 + gsnLoad8Wait(b, fromAt);
	const int32_t most = 18 + 2 * load;
	const int32_t seq = b->mem->waitstatesSeq32[iw ? GBA_REGION_IWRAM : GBA_REGION_EWRAM];
	const int32_t store = 1 + seq - b->mem->waitstatesNonseq32[iw ? GBA_REGION_IWRAM : GBA_REGION_EWRAM] + 4 * (seq + 1);
	const uint32_t r4 = r[4], volume = r[11];
	uint32_t a0 = r[0], a1 = r[1], a2 = r[10], a3 = r[14];
	uint32_t low = r[6], phase = r[7], r9 = r[9], delta = r[12], left = r[8], sum = 0;
	int32_t cycles = b->cycles;
	bool z = b->z;
	// What the flags come from: nothing here yet, a sample's last subs (or its
	// adds, below 1.0 with no new byte), the count's subs.
	enum { AS_BEFORE, BY_SAMPLE, BY_PHASE, BY_COUNT } flags = AS_BEFORE;
	unsigned done = 0;
	int half = step / 6, part = step % 6;
#define GS_MIX8_SAMPLE(ACC, PART) \
		if (cycles + most > ne || from >= fromEnd) { \
			part = PART; \
			goto out; \
		} \
		if ((PART == 1 && !half) || !z) { \
			r9 = phase * delta; \
			cycles += 1 + gsnMulWait(delta); \
		} else { \
			cycles += 1; \
		} \
		if (v == 0) { \
			r9 = (uint32_t) ((int32_t) r9 >> 22) + (low << 1); \
		} else { \
			r9 = low + (uint32_t) ((int32_t) r9 >> 23); \
			if (v == 1) { \
				low += delta; \
			} else { \
				phase += r4; \
			} \
		} \
		if (r9) { \
			ACC += volume * r9; \
			cycles += 4 + gsnMulWait(r9); \
		} else { \
			cycles += 3; \
		} \
		flags = BY_SAMPLE; \
		if (v == 0) { \
			phase += r4; \
			if ((int32_t) phase >= 0) { \
				low += delta; \
				delta = (uint32_t) (int32_t) *++from - low; \
				z = !delta; \
				cycles += 4 + load; \
			} else { \
				sum = phase; \
				flags = BY_PHASE; \
				z = false; \
				cycles += 5; \
			} \
		} else if (v == 1) { \
			phase += r4; \
			if ((int32_t) phase >= 0) { \
				low = (uint32_t) (int32_t) *++from; \
				cycles += load; \
			} else { \
				cycles += 1; \
			} \
			delta = (uint32_t) (int32_t) *++from - low; \
			z = !delta; \
			cycles += 3 + load; \
		} else { \
			from += phase >> 23; \
			low = (uint32_t) (int32_t) *from; \
			delta = (uint32_t) (int32_t) *++from - low; \
			z = !delta; \
			cycles += 3 + 2 * load; \
		} \
		phase &= 0x007FFFFFu; \
		++done
	if (step == 12) {
		half = 2;
		part = 0;
	}
	while (true) {
		if (half == 2) {
			if (cycles + 4 > ne) {
				break;
			}
			left -= 8;
			++done;
			flags = BY_COUNT;
			half = 0;
			if ((int32_t) (left + 8) <= 8) {
				cycles += 2;
				half = 3;
				break;
			}
			cycles += 4;
		}
		switch (part) {
		case 0:
			if (cycles + store + 1 > ne || at + 16 > mixMask + 1) {
				goto out;
			}
			LOAD_32(a0, at, mix);
			LOAD_32(a1, at + 4, mix);
			LOAD_32(a2, at + 8, mix);
			LOAD_32(a3, at + 12, mix);
			cycles += store + 1;
			++done;
			// Fall through
		case 1:
			GS_MIX8_SAMPLE(a0, 1);
			// Fall through
		case 2:
			GS_MIX8_SAMPLE(a1, 2);
			// Fall through
		case 3:
			GS_MIX8_SAMPLE(a2, 3);
			// Fall through
		case 4:
			GS_MIX8_SAMPLE(a3, 4);
			// Fall through
		default:
			if (cycles + store > ne || at + 16 > mixMask + 1) {
				part = 5;
				goto out;
			}
			STORE_32(a0, at, mix);
			STORE_32(a1, at + 4, mix);
			STORE_32(a2, at + 8, mix);
			STORE_32(a3, at + 12, mix);
			cycles += store;
			at += 16;
			++done;
		}
		part = 0;
		++half;
	}
out:
#undef GS_MIX8_SAMPLE
	if (!done) {
		return step;
	}
	r[0] = a0;
	r[1] = a1;
	r[10] = a2;
	r[14] = a3;
	r[3] += from - fromStart;
	r[5] += at - (r[5] & mixMask);
	r[6] = low;
	r[7] = phase;
	r[8] = left;
	r[9] = r9;
	r[12] = delta;
	b->cycles = cycles;
	if (flags == BY_SAMPLE) {
		gsnSubs(b, delta + low, low);
	} else if (flags == BY_PHASE) {
		gsnAdds(b, sum - r4, r4);
	} else if (flags == BY_COUNT) {
		gsnSubs(b, left + 8, 8);
	}
	gsIwramWriteGen += iw;
	*steps += done;
	return half == 3 ? 13 : half == 2 ? 12 : half * 6 + part;
}

// Called at a sample's mul(ne) or a half's ldm inside the loop (arm.c, and
// gsTryMixOutJump for the first sample's mul).
__attribute__((noinline)) bool gsTryGs2Mix8Jump(struct ARMCore* cpu) {
	struct GBA* gba = (struct GBA*) cpu->master;
	++gs2Mix8Dbg[0];
	int step = _gs2Mix8Step(cpu->gprs[ARM_PC] - WORD_SIZE_ARM);
	if (step < 0 || !gsHleMixOutEnabled || !gsnUsable(cpu, gba) || cpu->gprs[2] != 0xFF000000u) {
		++gs2Mix8Dbg[1];
		return false;
	}
	int v = _gs2Mix8Variant(gba);
	if (v < 0) {
		++gs2Mix8Dbg[2];
		return false;
	}
	struct GsNative b;
	gsnBegin(&b, cpu, gba);
	uint32_t* r = b.r;
	unsigned steps = 0;
	bool done = false;
	step = v == 0 ? _gs2Mix8Run(&b, 0, step, cpu->nextEvent, &steps) : v == 1 ? _gs2Mix8Run(&b, 1, step, cpu->nextEvent, &steps) :
	                                                                            _gs2Mix8Run(&b, 2, step, cpu->nextEvent, &steps);
	if (step == 13) {
		done = true;
	}
	// (What it left, if it may: other memory.)
	while (!done) {
		int32_t max = _gs2Mix8StepMax(&b, v, step);
		if (!max || b.cycles + max > cpu->nextEvent) {
			break;
		}
		switch (step) {
		case 0:
		case 6:
			gsnLoadMask(&b, r[5], 0x4403);
			break;
		case 5:
		case 11:
			gsnStoreMask(&b, r[5], 0x4403);
			r[5] += 16;
			break;
		case 12: {
			// subs r8, r8, #8; bgt
			r[8] = gsnSubs(&b, r[8], 8);
			b.cycles += b.p;
			bool more = gsnGt(&b);
			gsnBranch(&b, more);
			if (!more) {
				done = true;
			}
			break;
		}
		default: {
			int k = step < 5 ? step - 1 : step - 7;
			static const uint8_t accReg[4] = { 0, 1, 10, 14 };
			_gs2Mix8Sample(&b, v, step == 1, &r[accReg[k]]);
			break;
		}
		}
		++steps;
		step = step == 12 ? 0 : step + 1;
	}
	if (!steps) {
		return false;
	}
	gsnEnd(&b, cpu, done ? GS2_MIX8_EXIT : 0x03000000u + gs2Mix8StepPc[step]);
	gs2Mix8Passes += steps;
	return true;
}

/* The Lost Age's output pass (0x03000DB0-0x03000E64, two samples a pass,
 * r9 counting down by 2): the mix words at r0 (two 16.16 stereo pairs) are
 * checked for overflow (bne into the clipping at 0x03000EC0), rounded, packed
 * into 8-bit samples stored at r5 + r3 / r5 and the word at r5, then the next
 * mix words start from the echo (ldrsb r5 * r1 + r5 + r3 * r6, the packed
 * output >> 19) plus the bytes at sl. The game patches the closing bgt to go
 * back to 0x03000DB0 (rounding adds first) or 0x03000DB8. Runs whole passes
 * from those or 0x03000DCC while one fits before the next event, the rest
 * one instruction at a time; the clipping (0x03000EC0, back at 0x03000DCC)
 * is the interpreter's.
 */
#define GS2_OUT_ADDS 0x03000DB0u
#define GS2_OUT_CHECK 0x03000DB8u
#define GS2_OUT_BODY 0x03000DCCu
#define GS2_OUT_EXIT 0x03000E68u
unsigned gs2OutPasses = 0;


// strh: like gsnStore8 (same 16-bit bus waits), halfword aligned.
static inline void _gs2Store16(struct GsNative* b, uint32_t address, uint32_t value) {
	if (gsnIwram(address)) {
		b->cycles += b->p + b->ns + 1;
		++gsIwramWriteGen;
		STORE_16(value, address & (GBA_SIZE_IWRAM - 2), b->mem->iwram);
	} else {
		b->cycles += b->p + b->ns + 1 + b->ew16;
		STORE_16(value, address & (GBA_SIZE_EWRAM - 2), b->mem->wram);
	}
}

static inline uint32_t _gs2Ror(uint32_t x, int n) {
	return (x >> n) | (x << (32 - n));
}

// Whether a pass's memory is plain: the four bytes at r5 and r5 + r3 (RAM,
// r5 word aligned), the two at sl and sl + 2, the mix words at r0.
static bool _gs2OutMemOk(struct GsNative* b) {
	uint32_t* r = b->r;
	uint32_t a = r[5], e = r[5] + r[3];
	if ((a & 3) || !gsnRam(a) || (a >> BASE_OFFSET) != ((a + 3) >> BASE_OFFSET) || !gsnRam(e) ||
	    (e >> BASE_OFFSET) != ((e + 3) >> BASE_OFFSET)) {
		return false;
	}
	if (!gsnReadable8(b, r[10]) || !gsnReadable8(b, r[10] + 2) || (r[10] >> BASE_OFFSET) != ((r[10] + 2) >> BASE_OFFSET)) {
		return false;
	}
	uint32_t m = r[0];
	return !(m & 3) && gsnRam(m) && (m >> BASE_OFFSET) == ((m + 15) >> BASE_OFFSET);
}

// One whole pass from `*pc` (ADDS, CHECK or BODY) back to `head` or out of
// the loop (GS2_OUT_EXIT). False when it would clip (left at CHECK: the
// interpreter's) or its memory isn't plain (left at BODY: the stepper's).
static bool _gs2OutPass(struct GsNative* b, uint32_t* pc, uint32_t head) {
	uint32_t* r = b->r;
	if (*pc == GS2_OUT_ADDS) {
		// add r2, r2, lr, lsr #9; add r4, r4, lr, lsr #9
		r[2] += r[14] >> 9;
		r[4] += r[14] >> 9;
		b->cycles += 2 * b->p;
		*pc = GS2_OUT_CHECK;
	}
	if (*pc == GS2_OUT_CHECK) {
		// eor ip, r2, r2, lsl #1; ands ip, ip, lr; eoreq ip, r4, r4, lsl #1;
		// andseq ip, ip, lr; bne (clip): left to the interpreter.
		uint32_t t2 = (r[2] ^ (r[2] << 1)) & r[14];
		uint32_t t4 = (r[4] ^ (r[4] << 1)) & r[14];
		if (t2 || t4) {
			return false;
		}
		r[12] = 0;
		b->n = false;
		b->z = true;
		b->cycles += 5 * b->p;
		*pc = GS2_OUT_BODY;
	}
	if (!_gs2OutMemOk(b)) {
		return false;
	}
	uint32_t lr = r[14], m8 = r[8];
	// Round and pack the left (r2) and right (r4) pairs.
	uint32_t ip = r[2] & lr;
	ip = r[2] + (ip >> 9);
	r[2] = ip - (lr >> 9);
	ip = m8 & _gs2Ror(ip, 15);
	r[7] = m8 & _gs2Ror(r[2], 15);
	ip = r[7] | (ip >> 8);
	uint32_t fp = r[4] & lr;
	fp = r[4] + (fp >> 9);
	r[4] = fp - (lr >> 9);
	fp = m8 & _gs2Ror(fp, 15);
	r[7] = m8 & _gs2Ror(r[4], 15);
	r[7] = r[7] | (fp >> 8);
	b->cycles += 12 * b->p;
	// The echo: ldrsb r2, [r5]; mul; ldrsb r4, [r5, #2]; mul;
	// ldrsb fp, [r5, r3]!; mla; ldrsb fp, [r5, #2]!; mla
	r[2] = (uint32_t) (int8_t) gsnLoad8(b, r[5]);
	r[2] = gsnMul(b, r[1], r[2]);
	r[4] = (uint32_t) (int8_t) gsnLoad8(b, r[5] + 2);
	r[4] = gsnMul(b, r[1], r[4]);
	r[5] += r[3];
	fp = (uint32_t) (int8_t) gsnLoad8(b, r[5]);
	r[2] = gsnMla(b, r[6], fp, r[2]);
	r[5] += 2;
	fp = (uint32_t) (int8_t) gsnLoad8(b, r[5]);
	r[4] = gsnMla(b, r[6], fp, r[4]);
	// strh r7, [r5], #-2; strh ip, [r5], -r3; then the packed word at r5
	_gs2Store16(b, r[5], r[7]);
	r[5] -= 2;
	_gs2Store16(b, r[5], ip);
	r[5] -= r[3];
	r[7] &= ~0xFFFFu;
	r[7] |= ip >> 16;
	b->cycles += 3 * b->p;
	gsnStore32(b, r[5], r[7]);
	r[5] += 4;
	// and r7, r7, r8; add r7, r7, r7, lsr #7; add r4, r4, r7, asr #19;
	// rors r7, r7, #16; add r2, r2, r7, asr #19
	r[7] &= m8;
	r[7] += r[7] >> 7;
	r[4] += (uint32_t) ((int32_t) r[7] >> 19);
	r[7] = _gs2Ror(r[7], 16);
	b->n = r[7] >> 31;
	b->z = !r[7];
	b->c = r[7] >> 31;
	r[2] += (uint32_t) ((int32_t) r[7] >> 19);
	b->cycles += 5 * b->p;
	// ldrsb fp, [sl], #2; add r2, r2, fp, lsl #21 (twice, into r4)
	fp = (uint32_t) (int8_t) gsnLoad8Any(b, r[10]);
	r[10] += 2;
	r[2] += fp << 21;
	fp = (uint32_t) (int8_t) gsnLoad8Any(b, r[10]);
	r[10] += 2;
	r[4] += fp << 21;
	b->cycles += 2 * b->p;
	r[11] = fp;
	r[12] = ip;
	// stmia r0!, {r2, r4}; subs r9, r9, #2; ldmgt r0, {r2, r4}; bgt
	gsnStoreMask(b, r[0], 0x14);
	r[0] += 8;
	r[9] = gsnSubs(b, r[9], 2);
	b->cycles += b->p;
	bool more = gsnGt(b);
	if (more) {
		gsnLoadMask(b, r[0], 0x14);
	} else {
		b->cycles += b->p;
	}
	gsnBranch(b, more);
	*pc = more ? head : GS2_OUT_EXIT;
	return true;
}

unsigned gs2OutSteps = 0;

// The pass one instruction at a time (the one an event falls in, and the
// rest of it after the event): the instruction at `*pc`, exactly as the
// interpreter runs it. False (nothing done) where the interpreter has to:
// the clipping branch taken, or an access that isn't plain RAM.
static bool _gs2OutStep(struct GsNative* b, uint32_t* pc, uint32_t head) {
	uint32_t* r = b->r;
	uint32_t a;
	switch (*pc) {
	case 0x03000DB0u: // add r2, r2, lr, lsr #9
		r[2] += r[14] >> 9;
		break;
	case 0x03000DB4u: // add r4, r4, lr, lsr #9
		r[4] += r[14] >> 9;
		break;
	case 0x03000DB8u: // eor ip, r2, r2, lsl #1
		r[12] = r[2] ^ (r[2] << 1);
		break;
	case 0x03000DBCu: // ands ip, ip, lr (shifter carry: C as it was)
		r[12] &= r[14];
		b->n = r[12] >> 31;
		b->z = !r[12];
		break;
	case 0x03000DC0u: // eoreq ip, r4, r4, lsl #1
		if (b->z) {
			r[12] = r[4] ^ (r[4] << 1);
		}
		break;
	case 0x03000DC4u: // andseq ip, ip, lr
		if (b->z) {
			r[12] &= r[14];
			b->n = r[12] >> 31;
			b->z = !r[12];
		}
		break;
	case 0x03000DC8u: // bne 0x03000EC0 (clipping): the interpreter's
		if (!b->z) {
			return false;
		}
		break;
	case 0x03000DCCu: // and ip, r2, lr
		r[12] = r[2] & r[14];
		break;
	case 0x03000DD0u: // add ip, r2, ip, lsr #9
		r[12] = r[2] + (r[12] >> 9);
		break;
	case 0x03000DD4u: // sub r2, ip, lr, lsr #9
		r[2] = r[12] - (r[14] >> 9);
		break;
	case 0x03000DD8u: // and ip, r8, ip, ror #15
		r[12] = r[8] & _gs2Ror(r[12], 15);
		break;
	case 0x03000DDCu: // and r7, r8, r2, ror #15
		r[7] = r[8] & _gs2Ror(r[2], 15);
		break;
	case 0x03000DE0u: // orr ip, r7, ip, lsr #8
		r[12] = r[7] | (r[12] >> 8);
		break;
	case 0x03000DE4u: // and fp, r4, lr
		r[11] = r[4] & r[14];
		break;
	case 0x03000DE8u: // add fp, r4, fp, lsr #9
		r[11] = r[4] + (r[11] >> 9);
		break;
	case 0x03000DECu: // sub r4, fp, lr, lsr #9
		r[4] = r[11] - (r[14] >> 9);
		break;
	case 0x03000DF0u: // and fp, r8, fp, ror #15
		r[11] = r[8] & _gs2Ror(r[11], 15);
		break;
	case 0x03000DF4u: // and r7, r8, r4, ror #15
		r[7] = r[8] & _gs2Ror(r[4], 15);
		break;
	case 0x03000DF8u: // orr r7, r7, fp, lsr #8
		r[7] = r[7] | (r[11] >> 8);
		break;
	case 0x03000DFCu: // ldrsb r2, [r5]
		if (!gsnRam(r[5])) {
			return false;
		}
		r[2] = (uint32_t) (int8_t) gsnLoad8(b, r[5]);
		goto counted;
	case 0x03000E00u: // mul r2, r1, r2
		r[2] = gsnMul(b, r[1], r[2]);
		goto counted;
	case 0x03000E04u: // ldrsb r4, [r5, #2]
		if (!gsnRam(r[5] + 2)) {
			return false;
		}
		r[4] = (uint32_t) (int8_t) gsnLoad8(b, r[5] + 2);
		goto counted;
	case 0x03000E08u: // mul r4, r1, r4
		r[4] = gsnMul(b, r[1], r[4]);
		goto counted;
	case 0x03000E0Cu: // ldrsb fp, [r5, r3]!
		a = r[5] + r[3];
		if (!gsnRam(a)) {
			return false;
		}
		r[5] = a;
		r[11] = (uint32_t) (int8_t) gsnLoad8(b, a);
		goto counted;
	case 0x03000E10u: // mla r2, r6, fp, r2
		r[2] = gsnMla(b, r[6], r[11], r[2]);
		goto counted;
	case 0x03000E14u: // ldrsb fp, [r5, #2]!
		a = r[5] + 2;
		if (!gsnRam(a)) {
			return false;
		}
		r[5] = a;
		r[11] = (uint32_t) (int8_t) gsnLoad8(b, a);
		goto counted;
	case 0x03000E18u: // mla r4, r6, fp, r4
		r[4] = gsnMla(b, r[6], r[11], r[4]);
		goto counted;
	case 0x03000E1Cu: // strh r7, [r5], #-2
		if (!gsnRam(r[5])) {
			return false;
		}
		_gs2Store16(b, r[5], r[7]);
		r[5] -= 2;
		goto counted;
	case 0x03000E20u: // strh ip, [r5], -r3
		if (!gsnRam(r[5])) {
			return false;
		}
		_gs2Store16(b, r[5], r[12]);
		r[5] -= r[3];
		goto counted;
	case 0x03000E24u: // bic r7, r7, #255
		r[7] &= ~0xFFu;
		break;
	case 0x03000E28u: // bic r7, r7, #65280
		r[7] &= ~0xFF00u;
		break;
	case 0x03000E2Cu: // orr r7, r7, ip, lsr #16
		r[7] |= r[12] >> 16;
		break;
	case 0x03000E30u: // str r7, [r5], #4
		if (!gsnRam(r[5])) {
			return false;
		}
		gsnStore32(b, r[5], r[7]);
		r[5] += 4;
		goto counted;
	case 0x03000E34u: // and r7, r7, r8
		r[7] &= r[8];
		break;
	case 0x03000E38u: // add r7, r7, r7, lsr #7
		r[7] += r[7] >> 7;
		break;
	case 0x03000E3Cu: // add r4, r4, r7, asr #19
		r[4] += (uint32_t) ((int32_t) r[7] >> 19);
		break;
	case 0x03000E40u: // rors r7, r7, #16
		r[7] = _gs2Ror(r[7], 16);
		b->n = r[7] >> 31;
		b->z = !r[7];
		b->c = r[7] >> 31;
		break;
	case 0x03000E44u: // add r2, r2, r7, asr #19
		r[2] += (uint32_t) ((int32_t) r[7] >> 19);
		break;
	case 0x03000E48u: // ldrsb fp, [sl], #2 (both)
	case 0x03000E50u:
		if (!gsnReadable8(b, r[10])) {
			return false;
		}
		r[11] = (uint32_t) (int8_t) gsnLoad8Any(b, r[10]);
		r[10] += 2;
		goto counted;
	case 0x03000E4Cu: // add r2, r2, fp, lsl #21
		r[2] += r[11] << 21;
		break;
	case 0x03000E54u: // add r4, r4, fp, lsl #21
		r[4] += r[11] << 21;
		break;
	case 0x03000E58u: // stmia r0!, {r2, r4}
		if (!gsnRam(r[0]) || (r[0] >> BASE_OFFSET) != ((r[0] + 7) >> BASE_OFFSET)) {
			return false;
		}
		gsnStoreMask(b, r[0], 0x14);
		r[0] += 8;
		goto counted;
	case 0x03000E5Cu: // subs r9, r9, #2
		r[9] = gsnSubs(b, r[9], 2);
		break;
	case 0x03000E60u: // ldmgt r0, {r2, r4}
		if (!gsnGt(b)) {
			break;
		}
		if (!gsnRam(r[0]) || (r[0] >> BASE_OFFSET) != ((r[0] + 7) >> BASE_OFFSET)) {
			return false;
		}
		gsnLoadMask(b, r[0], 0x14);
		goto counted;
	case 0x03000E64u: { // bgt head
		bool more = gsnGt(b);
		gsnBranch(b, more);
		*pc = more ? head : GS2_OUT_EXIT;
		++gs2OutSteps;
		return true;
	}
	default:
		return false;
	}
	b->cycles += b->p;
counted:
	*pc += WORD_SIZE_ARM;
	++gs2OutSteps;
	return true;
}

// Entered at any instruction of the pass (arm.c marks 0x03000DB0-0x03000E64):
// whole passes while one fits before the next event, and the pass an event
// falls in one instruction at a time up to it, so the interpreter runs none
// of it (before, it ran the pass an event fell in and the next one in full).
__attribute__((noinline)) bool gsTryGs2OutJump(struct ARMCore* cpu) {
	struct GBA* gba = (struct GBA*) cpu->master;
	uint32_t pc = cpu->gprs[ARM_PC] - WORD_SIZE_ARM;
	bool stepping = true;
#ifdef GS_PERF_LOG
	// natmask / actab gate 26 off: whole passes only, from a pass's head (the A/B).
	extern uint32_t gsNatMask;
	stepping = (gsNatMask >> 26) & 1;
	if (!stepping && pc != GS2_OUT_ADDS && pc != GS2_OUT_CHECK && pc != GS2_OUT_BODY) {
		return false;
	}
#endif
	if (pc - GS2_OUT_ADDS > GS2_OUT_EXIT - WORD_SIZE_ARM - GS2_OUT_ADDS || !gsHleMixOutEnabled || !gsnUsable(cpu, gba) ||
	    !_sigAt(gba, GS2_OUT_ADDS, GS_SIG(45, 0x72FE77CEu))) {
		return false;
	}
	uint32_t back;
	LOAD_32(back, 0xE64, gba->memory.iwram);
	uint32_t head;
	if (back == 0xCAFFFFD3u) {
		head = GS2_OUT_CHECK;
	} else if (back == 0xCAFFFFD1u) {
		head = GS2_OUT_ADDS;
	} else {
		return false;
	}
	struct GsNative b;
	gsnBegin(&b, cpu, gba);
	const int32_t start = b.cycles;
	const int32_t ne = cpu->nextEvent;
	int32_t w = b.ew32 > b.ew16 ? b.ew32 : b.ew16;
	int32_t sw = gsnLoad8Wait(&b, b.r[10]);
	int32_t passMax = 48 * b.p + 16 * b.ns + 4 * (2 + w) + 2 * (sw + 2) + 18 + 3 * (1 + w) + 2 * (2 + 2 * (2 + w)) + b.branch;
	unsigned passes = 0;
	while (pc != GS2_OUT_EXIT) {
		if ((pc == GS2_OUT_ADDS || pc == GS2_OUT_CHECK || pc == GS2_OUT_BODY) && b.cycles + passMax <= ne) {
			if (_gs2OutPass(&b, &pc, head)) {
				++passes;
				continue;
			}
			if (pc != GS2_OUT_BODY) {
				break; // it clips: the interpreter's
			}
		}
		if (!stepping || b.cycles >= ne || !_gs2OutStep(&b, &pc, head)) {
			break;
		}
	}
	if (b.cycles == start) {
		return false;
	}
	gsnEnd(&b, cpu, pc);
	gs2OutPasses += passes;
	return true;
}

/* The Lost Age's textured triangles (summons, Psynergy): the routine its
 * effects copy into IWRAM (at 0x030056xx-0x03005Dxx, seven variants) fills
 * each line with a loop of two equal texel bodies, the second one a DMA copy
 * of the first. The variants differ in how a texel lands: copied, the lighter
 * of both, or added up to 63; the last three skip texels at or below a key.
 * Found by its opcodes wherever it is, both bodies checked on every entry
 * (the routine patches its own texture shifts). Entered at the start of any
 * texel, it stops at one before the next event.
 */
enum { GS_TRI_COPY, GS_TRI_MAX, GS_TRI_ADD, GS_TRI_KEYCOPY, GS_TRI_KEYMAX, GS_TRI_KEYADD, GS_TRI_KINDS };
// Words of a body, and the signature of all but its first two.
static const uint8_t gsTriLen[GS_TRI_KINDS] = { 7, 9, 11, 10, 11, 13 };
static const uint32_t gsTriSig[GS_TRI_KINDS] = { 0xF18BADB0u, 0xA1618C04u, 0x957B1476u, 0x8AC6654Au, 0xD8F6F2FEu, 0xC880FDA0u };
unsigned gsTriSpans = 0;
unsigned gsTriTexels = 0;

struct GsTri {
	int kind;
	int len; // words of a body
	uint32_t key;
	int shiftV, shiftU; // of ip: into the masked part, into the low one (32: none)
};

// The body at `w`, or false.
static inline bool _triBody(const uint32_t* w, struct GsTri* t) {
	if ((w[0] & 0xFFFFF01Fu) != 0xE00BA00Cu || (w[1] & 0xFFFFF07Fu) != 0xE18AA02Cu) {
		return false;
	}
	int v = (w[0] >> 7) & 31;
	int type = (w[0] >> 5) & 3;
	if (type > 1 || (!type && v) || (type && !v)) {
		return false; // plain ip, or lsr #1-31
	}
	t->shiftV = v;
	t->shiftU = (w[1] >> 7) & 31 ? (w[1] >> 7) & 31 : 32;
	// The rest by its signature (gs_sig.h), the key's value left out.
	t->key = 0;
	uint32_t h = GS_SIG_SEED;
	int i;
	for (i = 2; i < 13; ++i) {
		uint32_t word = w[i];
		if (i == 4 && (word >> 8) == 0xE25AA0u) { // subs sl, sl, #key
			t->key = word & 0xFF;
			word &= ~0xFFu;
		}
		h = gsSigStep(h, word);
		int k;
		for (k = 0; i >= 6 && k < GS_TRI_KINDS; ++k) {
			if (gsTriLen[k] == i + 1 && gsTriSig[k] == h) {
				t->kind = k;
				t->len = i + 1;
				return true;
			}
		}
	}
	return false;
}

// Texels from the start of body `half`; returns the body it stopped at, or 2
// once the loop ended.
static inline __attribute__((always_inline)) int _triRun(struct GsNative* b, const struct GsTri* t, const int kind, const uint8_t* tex, uint8_t* ram, uint32_t code, uint32_t codeSize, int half, int32_t ne) {
	const bool key = kind >= GS_TRI_KEYCOPY;
	uint32_t* r = b->r;
	const uint32_t r1 = r[1], base = r[2], step = r[9], mask = r[11];
	uint32_t ip = r[12], pos = r[7], sl = r[10], lr = r[14], left = r[0];
	const int shiftV = t->shiftV, shiftU = t->shiftU;
	const int32_t p = b->p;
	// The canvas, in IWRAM or EWRAM (by its line's address).
	const bool iw = gsnIwram(base);
	const uint32_t ramMask = iw ? GBA_SIZE_IWRAM - 1 : GBA_SIZE_EWRAM - 1;
	const int32_t ew = iw ? 0 : b->ew16;
	const int32_t store = p + b->ns + 1 + ew;
	const int32_t load = p + b->ns + gsnLoad8Wait(b, r[8]);
	const int32_t loadDst = p + b->ns + 2 + ew;
	// What every texel costs; skipping, storing or not is added below.
	const int32_t always = 5 * p + load + (key ? 2 * p : 0);
	const int32_t most = always + b->branch + loadDst + 3 * p + store + 2 * p + b->branch;
	int32_t cycles = b->cycles;
	uint32_t before = pos, sum = pos;
	int flags = 0; // 1: the last adds', 2: the last subs'
	unsigned n = 0;
	while (cycles + most <= ne) {
		uint32_t at = (pos << 3) | (pos >> 29);
		// (code: the loop itself, never drawn over natively; ~0 in EWRAM.)
		if (UNLIKELY(at >= 0x8000u || ((base + at) & ramMask) - code < codeSize)) {
			break;
		}
		uint8_t* dst = &ram[(base + at) & ramMask];
		sl = tex[(mask & (ip >> shiftV)) | (shiftU < 32 ? ip >> shiftU : 0)];
		ip += step;
		cycles += always;
		bool draw = true;
		if (key) {
			sl -= t->key;
			draw = (int32_t) sl > 0;
			if (!draw) {
				cycles += b->branch;
			}
		}
		if (draw) {
			if (kind == GS_TRI_COPY || kind == GS_TRI_KEYCOPY) {
				*dst = sl;
				cycles += store + (key ? p : 0);
			} else if (kind == GS_TRI_MAX || kind == GS_TRI_KEYMAX) {
				lr = *dst;
				cycles += loadDst + p;
				if ((int32_t) lr < (int32_t) sl) {
					*dst = sl;
					cycles += store;
				} else {
					cycles += p;
				}
			} else {
				lr = *dst + sl;
				if ((int32_t) lr >= 63) {
					lr = 63;
				}
				*dst = lr;
				cycles += loadDst + 3 * p + store;
			}
		}
		before = pos;
		sum = pos + r1;
		pos = sum < before ? sum : sum - 8; // subcc
		flags = 1;
		++n;
		if (!half) {
			half = 1;
			continue;
		}
		half = 0;
		uint32_t was = left;
		left -= 2;
		flags = 2;
		cycles += 2 * p;
		if ((int32_t) was <= 2) { // bgt: signed, as the flags say
			half = 2;
			break;
		}
		cycles += b->branch;
	}
	if (flags == 1) {
		b->n = sum >> 31;
		b->z = !sum;
		b->c = sum < before;
		b->v = ((~(before ^ r1)) & (before ^ sum)) >> 31;
	} else if (flags == 2) {
		uint32_t was = left + 2;
		b->n = left >> 31;
		b->z = !left;
		b->c = was >= 2;
		b->v = ((was ^ 2) & (was ^ left)) >> 31;
	}
	r[0] = left;
	r[7] = pos;
	r[10] = sl;
	r[12] = ip;
	r[14] = lr;
	b->cycles = cycles;
	gsIwramWriteGen += iw && n;
	gsTriTexels += n;
	return half;
}

// (gsTryGs2HalveJump, gsTryGs2Mix4Jump) A block transfer's cycles for `words` words in a region (gsnLoadMask's and
// gsnStoreMask's), without the load's extra one.
static inline int32_t _blockWait(const struct GsNative* b, uint32_t address, int words) {
	int region = address >> BASE_OFFSET;
	return b->p + b->ns + b->mem->waitstatesSeq32[region] - b->mem->waitstatesNonseq32[region] + words * (b->mem->waitstatesSeq32[region] + 1);
}

// The whole rows: a prologue that clips the row to the canvas and sets its
// texture position up, the texel loop, and the step to the next row. By the
// words of both parts (the prologue's 45 and the end's 9), one per variant;
// the last draws on a canvas 64 texels wide instead of 128.
#define GS_TRI_PRO 45
#define GS_TRI_END 9
static const struct {
	uint32_t sig;
	int8_t kind, log2w;
} gsTriRows[] = {
	{ 0xB1477392u, GS_TRI_COPY, 7 }, { 0xD8DEB3DEu, GS_TRI_MAX, 7 }, { 0xC076F41Au, GS_TRI_ADD, 7 }, { 0x8D36F41Au, GS_TRI_KEYMAX, 7 },
	{ 0x066E3446u, GS_TRI_KEYADD, 7 }, { 0xF42A9438u, GS_TRI_KEYCOPY, 7 }, { 0xA8CF10D2u, GS_TRI_COPY, 6 },
};
unsigned gsTriRowsRun = 0;

static inline int32_t _asr32(uint32_t v, int n) {
	return (int32_t) v >> n;
}

// One row's prologue and, when nothing of it shows, its end: 1 drawn (stopped
// at its first texel, `half`), 2 clipped away and stepped over (`more` rows
// or not), 0 it doesn't fit before the event.
static inline __attribute__((always_inline)) int _triRowStart(struct GsNative* b, const uint32_t* iwram, uint32_t literals, int log2w, int32_t endCost, int32_t ne, int* half) {
	uint32_t* r = b->r;
	const int32_t p = b->p, br = b->branch;
	const int32_t width = 1 << log2w;
	int32_t cost;
	uint32_t count = r[0];
	uint32_t ip, fp = 0, x, r2, u, v, c0, c1;
	if ((int32_t) r[3] < 0) {
		cost = 2 * p + br;
		goto clipped;
	}
	{
		int32_t top = _asr32(r[6], 16 + log2w);
		ip = top < 0 ? ~0u : top ? (uint32_t) width : (uint32_t) _asr32(r[6], 16);
		x = (uint32_t) _asr32(r[5], 16);
		count = (uint32_t) top;
		cost = 9 * p;
		int32_t out = _asr32(x, log2w);
		if (out) {
			cost += p; // the bmi
			if (out < 0) {
				cost += br + 2 * p;
				if ((int32_t) r[6] < 0) {
					cost += br;
					goto clipped;
				}
				fp = -x;
				x = 0;
				cost += 2 * p;
			} else {
				cost += 2 * p;
				if ((int32_t) r[6] >= (int32_t) (0x10000u << log2w)) {
					cost += br;
					goto clipped;
				}
				fp = x - (width - 1);
				x = width - 1;
				cost += 3 * p + br;
			}
			cost += p + gsnMulWait(fp) + b->ns + 3 * p;
			fp *= r[9];
			count = x - (uint32_t) _asr32(r[1], 29);
			if (count == ip) {
				cost += br;
				goto clipped;
			}
		} else {
			cost += br;
		}
		cost += 2 * p;
		count = x - ip;
		if (!count) {
			cost += br;
			goto clipped;
		}
		r2 = r[5] & 0xFF00;
		if ((int32_t) count < 0) {
			count = -count;
			r2 = 0x10000 - r2;
		}
		u = r[7];
		v = r[8];
		c0 = (uint32_t) _asr32(r[9], 16);
		c1 = (uint32_t) (int32_t) (int16_t) r[9];
		cost += 4 * p + 2 * p + 2 * p + 4 * p + 6 * p + p;
		if (c0) {
			u += r2 * c0;
			cost += 1 + gsnMulWait(c0) + b->ns;
		}
		if (c1) {
			v += r2 * c1;
			cost += 1 + gsnMulWait(c1) + b->ns;
		}
		cost += _blockWait(b, 0x03000000u, 3) + 1;
		*half = count & 1;
		if (*half) {
			cost += br;
		}
		if (b->cycles + cost > ne) {
			return 0;
		}
		b->cycles += cost;
		r[0] = count;
		r[12] = fp + ((u >> 16) << 16) + (v >> 16);
		uint32_t canvas;
		LOAD_32(canvas, literals & (GBA_SIZE_IWRAM - 4), iwram);
		LOAD_32(r[8], (literals + 4) & (GBA_SIZE_IWRAM - 4), iwram);
		LOAD_32(r[11], (literals + 8) & (GBA_SIZE_IWRAM - 4), iwram);
		r[10] = (uint32_t) _asr32(r[3], 3);
		r[2] = canvas + ((r[3] & 7) << 3) + (r[10] << (log2w + 3));
		r[4] = x;
		r[7] = (x & ~7u) | (x << 29);
		b->n = false;
		b->z = !(count & 1);
		b->c = false;
		b->v = false;
		return 1;
	}
clipped:
	if (b->cycles + cost + endCost > ne) {
		return 0;
	}
	b->cycles += cost;
	r[0] = count;
	return 2;
}

// A row's end: the edges and the texture position moved on, the next row or
// none. (`endCost` holds the taken branch too.)
static inline bool _triRowEnd(struct GsNative* b, uint32_t* iwram, int32_t endCost) {
	uint32_t* r = b->r;
	uint32_t* sp = &iwram[(r[13] & (GBA_SIZE_IWRAM - 1)) >> 2];
	uint32_t u = sp[0], v = sp[1];
	r[5] += sp[2];
	r[6] += sp[3];
	r[2] = u;
	r[4] = v;
	r[10] = sp[4];
	r[11] = sp[5];
	r[12] = sp[6];
	r[7] = sp[0] = u + r[10];
	r[8] = sp[1] = v + r[11];
	r[3] += 1;
	gsnSubs(b, r[3], r[12]);
	bool more = b->n != b->v;
	b->cycles += more ? endCost : endCost - b->branch;
	return more;
}

// The routine as last checked, setup (with its lower half) and rows, and its
// words: small triangles by the hundred cost more to check by signature than to
// draw. From one native to the next nothing else runs, and they keep clear of
// it; each time the interpreter has run it is compared again, as the game
// patches it with plain stores (which gsIwramWriteGen doesn't count).
static struct {
	bool setup, rows;
	bool shaded;
	uint32_t start, tail; // offsets in IWRAM: the setup, the lower half
	uint32_t headPc; // the rows
	struct GsTri t;
	int log2w;
	uint32_t words, rowWords;
	unsigned fresh;
	uint32_t copy[0x100];
} gsTriSeen;

static bool _triSeenSame(const struct GBA* gba, uint32_t from, uint32_t words) {
	const uint32_t* w = &((const uint32_t*) gba->memory.iwram)[(gsTriSeen.start >> 2) + from];
	const uint32_t* s = &gsTriSeen.copy[from];
	const uint32_t* const end = s + words;
	uint32_t other = 0;
	for (; s + 4 <= end && !other; s += 4, w += 4) {
		other = (s[0] ^ w[0]) | (s[1] ^ w[1]) | (s[2] ^ w[2]) | (s[3] ^ w[3]);
	}
	for (; s < end; ++s, ++w) {
		other |= *s ^ *w;
	}
	if (other) {
		gsTriSeen.setup = false;
		gsTriSeen.rows = false;
	}
	return !other;
}

// The part about to run compared again, once a chain (`fresh`): bit 0 the
// rows with their literals, bit 1 what is around them.
static void _triSeenCheck(const struct GBA* gba, bool setup) {
	const uint32_t rows = ((gsTriSeen.headPc & (GBA_SIZE_IWRAM - 1)) - gsTriSeen.start) >> 2;
	if (!setup) {
		if (gsTriSeen.rows && !(gsTriSeen.fresh & 1) && _triSeenSame(gba, rows, gsTriSeen.rowWords)) {
			gsTriSeen.fresh |= 1;
		}
	} else if (gsTriSeen.setup && !(gsTriSeen.fresh & 2)) {
		if (gsTriSeen.rows ? _triSeenSame(gba, 0, rows) && _triSeenSame(gba, rows + gsTriSeen.rowWords, gsTriSeen.words - rows - gsTriSeen.rowWords) :
		                     _triSeenSame(gba, 0, gsTriSeen.words)) {
			gsTriSeen.fresh |= 2;
		}
	}
}

static bool _triRowsJump(struct ARMCore* cpu) {
	struct GBA* gba = (struct GBA*) cpu->master;
	uint32_t pc = cpu->gprs[ARM_PC] - WORD_SIZE_ARM;
#ifdef GS_PERF_LOG
	extern uint32_t gsNatMask;
	if (!((gsNatMask >> 28) & 1)) {
		return false;
	}
#endif
	uint32_t off = pc & (GBA_SIZE_IWRAM - 1);
	if (!gsnIwram(pc) || (pc & 3) || off < 90 * 4 || off > GBA_SIZE_IWRAM - 100 * 4 || !gsnUsable(cpu, gba)) {
		return false;
	}
	uint32_t* iwram = (uint32_t*) gba->memory.iwram;
	const uint32_t* w = &iwram[off >> 2];
	// The pipeline holds what will run next: it has to be this same code.
	if (cpu->prefetch[0] != w[0] || cpu->prefetch[1] != w[1]) {
		return false;
	}
	// Where in a row: its head, a texel or its end.
	enum { AT_HEAD, AT_TEXEL, AT_END } at;
	struct GsTri t;
	const uint32_t* first;
	int half = 0;
	int log2w = 0;
	const uint32_t* end;
	const uint32_t* head;
	int i;
	// (Outside the ones seen, another copy's: by its signature.)
	if (gsTriSeen.rows && (pc - gsTriSeen.headPc) >> 2 < gsTriSeen.rowWords) {
		const uint32_t word = (pc - gsTriSeen.headPc) >> 2;
		const uint32_t len = gsTriSeen.t.len;
		if (!word) {
			at = AT_HEAD;
		} else if (word == GS_TRI_PRO + 2 * len + 2) {
			at = AT_END;
		} else if (word == GS_TRI_PRO || word == GS_TRI_PRO + len) {
			at = AT_TEXEL;
			half = word != GS_TRI_PRO;
		} else {
			return false;
		}
		t = gsTriSeen.t;
		log2w = gsTriSeen.log2w;
		head = w - word;
		end = head + GS_TRI_PRO + 2 * len + 2;
		goto known;
	}
	if (w[0] == 0xE1B0A1C3u) {
		at = AT_HEAD;
		first = w + GS_TRI_PRO;
	} else if (w[0] == 0xE89D1D94u) {
		at = AT_END;
		int len;
		for (len = 7; len <= 13; ++len) { // back over the count and two bodies
			if (((w - 2 - 2 * len)[0] & 0xFFFFF01Fu) == 0xE00BA00Cu && (w - 2 - len)[0] == (w - 2 - 2 * len)[0]) {
				break;
			}
		}
		if (len > 13) {
			return false;
		}
		first = w - 2 - 2 * len;
	} else {
		at = AT_TEXEL;
		first = NULL;
	}
	if (!_triBody(first ? first : w, &t)) {
		return false;
	}
	if (!first) {
		// The first body, with its copy and the count after it, or the second.
		half = w[t.len] == 0xE2500002u;
		first = half ? w - t.len : w;
	}
	end = first + 2 * t.len + 2;
	if (end[-2] != 0xE2500002u || end[-1] != (0xCA000000u | (uint32_t) ((-2 * t.len - 3) & 0xFFFFFF)) ||
	    memcmp(first, first + t.len, t.len * WORD_SIZE_ARM)) {
		return false;
	}
	head = first - GS_TRI_PRO;
	uint32_t h = GS_SIG_SEED;
	for (i = 0; i < GS_TRI_PRO; ++i) {
		h = gsSigStep(h, head[i]);
	}
	for (i = 0; i < GS_TRI_END; ++i) {
		h = gsSigStep(h, end[i]);
	}
	for (i = 0; i < (int) (sizeof(gsTriRows) / sizeof(*gsTriRows)); ++i) {
		if (gsTriRows[i].sig == h && gsTriRows[i].kind == t.kind) {
			log2w = gsTriRows[i].log2w;
		}
	}
known:;
	struct GsNative b;
	gsnBegin(&b, cpu, gba);
	if (!log2w || !gsnIwram(b.r[13]) || (b.r[13] & 3) || (b.r[13] & (GBA_SIZE_IWRAM - 1)) > GBA_SIZE_IWRAM - 28) {
		return false;
	}
	const uint32_t headPc = pc - (uint32_t) ((const uint8_t*) w - (const uint8_t*) head);
	const uint32_t code = (uint32_t) ((const uint8_t*) head - (const uint8_t*) iwram);
	// add r7, pc, #literals
	uint32_t imm = head[36] & 0xFF, rot = ((head[36] >> 8) & 15) * 2;
	const uint32_t literals = headPc + 36 * 4 + 8 + (rot ? ROR(imm, rot) : imm);
	const uint32_t codeSize = literals + 12 - headPc;
	const int32_t start = b.cycles;
	const int32_t ne = cpu->nextEvent;
	const int32_t endCost = _blockWait(&b, b.r[13], 7) + 1 + _blockWait(&b, b.r[13], 2) + 7 * b.p + b.branch;
	bool done = false;
	while (true) {
		if (at == AT_HEAD) {
			int what = _triRowStart(&b, iwram, literals, log2w, endCost, ne, &half);
			if (!what) {
				break;
			}
			at = what == 1 ? AT_TEXEL : AT_END;
		}
		if (at == AT_TEXEL) {
			// The texture, whole in RAM or in the cartridge; the canvas in RAM.
			uint32_t texAt = b.r[8];
			uint32_t reach = b.r[11] | (t.shiftU < 32 ? 0xFFFFFFFFu >> t.shiftU : 0);
			const uint8_t* tex;
			if (reach >= 0x40000u || !gsnRam(b.r[2]) || (b.r[2] & 0xFFFFFFu) > 0xFF0000u) {
				break;
			}
			if ((texAt >> BASE_OFFSET) == GBA_REGION_EWRAM && (texAt & (GBA_SIZE_EWRAM - 1)) + reach < GBA_SIZE_EWRAM) {
				tex = (const uint8_t*) gba->memory.wram + (texAt & (GBA_SIZE_EWRAM - 1));
			} else if (gsnIwram(texAt) && (texAt & (GBA_SIZE_IWRAM - 1)) + reach < GBA_SIZE_IWRAM) {
				tex = (const uint8_t*) gba->memory.iwram + (texAt & (GBA_SIZE_IWRAM - 1));
			} else if ((texAt >> BASE_OFFSET) - GBA_REGION_ROM0 <= GBA_REGION_ROM2_EX - GBA_REGION_ROM0 &&
			           ((texAt & (GBA_SIZE_ROM0 - 1)) + reach < gba->memory.romSize)) {
				tex = (const uint8_t*) gba->memory.rom + (texAt & (GBA_SIZE_ROM0 - 1));
			} else {
				break;
			}
			bool iw = gsnIwram(b.r[2]);
			uint8_t* ram = iw ? (uint8_t*) gba->memory.iwram : (uint8_t*) gba->memory.wram;
			const uint32_t avoid = iw ? code : 0x80000000u;
			switch (t.kind) {
			case GS_TRI_COPY:
				half = _triRun(&b, &t, GS_TRI_COPY, tex, ram, avoid, codeSize, half, ne);
				break;
			case GS_TRI_MAX:
				half = _triRun(&b, &t, GS_TRI_MAX, tex, ram, avoid, codeSize, half, ne);
				break;
			case GS_TRI_ADD:
				half = _triRun(&b, &t, GS_TRI_ADD, tex, ram, avoid, codeSize, half, ne);
				break;
			case GS_TRI_KEYCOPY:
				half = _triRun(&b, &t, GS_TRI_KEYCOPY, tex, ram, avoid, codeSize, half, ne);
				break;
			case GS_TRI_KEYMAX:
				half = _triRun(&b, &t, GS_TRI_KEYMAX, tex, ram, avoid, codeSize, half, ne);
				break;
			default:
				half = _triRun(&b, &t, GS_TRI_KEYADD, tex, ram, avoid, codeSize, half, ne);
				break;
			}
			if (half != 2) {
				break;
			}
			at = AT_END;
			if (b.cycles + endCost > ne) {
				break;
			}
		} else if (b.cycles + endCost > ne) { // (entered at a row's end)
			break;
		}
		++gsTriRowsRun;
		if (!_triRowEnd(&b, iwram, endCost)) {
			done = true;
			break;
		}
		at = AT_HEAD;
	}
	if (b.cycles == start) {
		return false;
	}
	++gsIwramWriteGen;
	if (gsTriSeen.setup) {
		if (!gsTriSeen.rows && code >= gsTriSeen.start && code + codeSize <= gsTriSeen.start + gsTriSeen.words * 4) {
			gsTriSeen.rows = true;
			gsTriSeen.fresh |= 1;
			gsTriSeen.rowWords = codeSize / 4;
			gsTriSeen.headPc = headPc;
			gsTriSeen.t = t;
			gsTriSeen.log2w = log2w;
		}
		// The canvas over the setup: it has to be checked again.
		uint32_t canvas;
		LOAD_32(canvas, literals & (GBA_SIZE_IWRAM - 4), iwram);
		const uint32_t lowest = canvas & (GBA_SIZE_IWRAM - 1);
		if (gsnIwram(canvas) && lowest < gsTriSeen.tail + 0x100 && lowest + (1u << (2 * log2w)) > gsTriSeen.start) {
			gsTriSeen.setup = false;
			gsTriSeen.rows = false;
		}
	}
	uint32_t next = headPc;
	if (done) {
		next += (uint32_t) ((const uint8_t*) (end + GS_TRI_END) - (const uint8_t*) head);
	} else if (at == AT_TEXEL) {
		next += (GS_TRI_PRO + half * t.len) * WORD_SIZE_ARM;
	} else if (at == AT_END) {
		next += (uint32_t) ((const uint8_t*) end - (const uint8_t*) head);
	}
	gsnEnd(&b, cpu, next);
	++gsTriSpans;
	return true;
}

/* What comes before those rows: the triangle fetched, sorted, its edges and
 * texture steps worked out, and after them its lower half. Generated
 * (tools/gs3d/gen_tri_setup.py) for the seven variants, with the shaded form
 * the game writes over the back-face test; entered at a few of its points.
 */
static inline bool _triReadable(const struct GBA* gba, uint32_t ea, int size) {
	uint32_t region = ea >> BASE_OFFSET;
	if (ea & 3) {
		return false;
	}
	if (region == GBA_REGION_IWRAM) {
		return (ea & (GBA_SIZE_IWRAM - 1)) + size <= GBA_SIZE_IWRAM;
	}
	if (region == GBA_REGION_EWRAM) {
		return (ea & (GBA_SIZE_EWRAM - 1)) + size <= GBA_SIZE_EWRAM;
	}
	return (region & ~1) == GBA_REGION_ROM0 && (ea & (GBA_SIZE_ROM0 - 1)) + size <= gba->memory.romSize;
}

static inline uint32_t _triRead(const struct GBA* gba, uint32_t ea) {
	uint32_t region = ea >> BASE_OFFSET, value;
	if (region == GBA_REGION_IWRAM) {
		LOAD_32(value, ea & (GBA_SIZE_IWRAM - 4), gba->memory.iwram);
	} else if (region == GBA_REGION_EWRAM) {
		LOAD_32(value, ea & (GBA_SIZE_EWRAM - 4), gba->memory.wram);
	} else {
		LOAD_32(value, ea & (GBA_SIZE_ROM0 - 4), gba->memory.rom);
	}
	return value;
}

// Only IWRAM, and not over the routine itself.
static inline bool _triWritable(uint32_t ea, int size, uint32_t code, uint32_t codeSize) {
	return gsnIwram(ea) && !(ea & 3) && (ea & (GBA_SIZE_IWRAM - 1)) + size <= GBA_SIZE_IWRAM &&
	       ((ea - code + size - 1) & (GBA_SIZE_IWRAM - 1)) >= codeSize + size - 1;
}

static inline int32_t _triWait32(const struct GBA* gba, uint32_t ea) {
	return gsnIwram(ea) ? 0 : gba->memory.waitstatesNonseq32[ea >> BASE_OFFSET];
}

static inline int32_t _triWaitN(const struct GBA* gba, uint32_t ea, int words) {
	int region = ea >> BASE_OFFSET;
	return region == GBA_REGION_IWRAM ? words : gba->memory.waitstatesSeq32[region] - gba->memory.waitstatesNonseq32[region] + words * (gba->memory.waitstatesSeq32[region] + 1);
}

static inline int32_t _umulWait(uint32_t s) {
	return !(s & 0xFFFFFF00) ? 1 : !(s & 0xFFFF0000) ? 2 : !(s & 0xFF000000) ? 3 : 4;
}

#include "gs_gen/gs2_trisetup.inc"

unsigned gsTriSetups = 0;

static bool _triSetupJump(struct ARMCore* cpu) {
	struct GBA* gba = (struct GBA*) cpu->master;
	const uint32_t pc = cpu->gprs[ARM_PC] - WORD_SIZE_ARM;
	const uint32_t off = pc & (GBA_SIZE_IWRAM - 1);
#ifdef GS_PERF_LOG
	extern uint32_t gsNatMask;
	if (!((gsNatMask >> 30) & 1)) {
		return false;
	}
#endif
	if (!gsnIwram(pc) || (pc & 3) || !gsnUsable(cpu, gba) || cpu->memory.activeSeqCycles32 || cpu->memory.activeNonseqCycles32) {
		return false;
	}
	const uint32_t* iwram = (const uint32_t*) gba->memory.iwram;
	const uint32_t op = iwram[off >> 2];
	if (cpu->prefetch[0] != op || cpu->prefetch[1] != iwram[(off >> 2) + 1]) {
		return false;
	}
	const uint32_t base = pc - off;
	if (gsTriSeen.setup) {
		// (It knows its entries: another place, false.)
		if (_triSetup(cpu, gba, pc, base + gsTriSeen.start, base + gsTriSeen.tail, gsTriSeen.tail - gsTriSeen.start + GS_TRI_TAIL_WORDS * 4, gsTriSeen.shaded)) {
			++gsTriSetups;
			return true;
		}
		if (off - gsTriSeen.start <= gsTriSeen.tail - gsTriSeen.start) {
			return false;
		}
	}
	// Its start: from the entry's place in it, or from the lower half's last branch.
	int32_t start = -1;
	unsigned i;
	if ((op & ~0xFFu) == 0xE3530000u) { // cmp r3, #canvas
		if (off > GBA_SIZE_IWRAM - GS_TRI_TAIL_WORDS * 4) {
			return false;
		}
		uint32_t back = iwram[(off >> 2) + GS_TRI_TAIL_WORDS - 1];
		if ((back >> 24) != 0xEA) {
			return false;
		}
		start = (int32_t) off + (GS_TRI_TAIL_WORDS - 1) * 4 + 8 + ((int32_t) (back << 8) >> 6) - GS_TRI_TAIL_BACK;
	} else {
		for (i = 0; i < sizeof(gsTriEntry) / sizeof(*gsTriEntry); ++i) {
			if (gsTriEntry[i].op == op) {
				start = (int32_t) off - gsTriEntry[i].at;
			}
		}
	}
	if (start < 8 || start > (int32_t) (GBA_SIZE_IWRAM - 0x400)) {
		return false;
	}
	const uint32_t* w = &iwram[start >> 2];
	const uint32_t branch = w[GS_TRI_TAIL_BRANCH];
	const uint32_t tail = (uint32_t) start + GS_TRI_TAIL_BRANCH * 4 + 8 + ((uint32_t) ((int32_t) (branch << 8) >> 6));
	if ((branch >> 24) != 0x0A || tail - (uint32_t) start < GS_TRI_SETUP_WORDS * 4 || tail - (uint32_t) start > 0x400 - GS_TRI_TAIL_WORDS * 4 ||
	    ((op & ~0xFFu) == 0xE3530000u && tail != off)) {
		return false;
	}
	const uint32_t* t = &iwram[tail >> 2];
	uint32_t h = GS_SIG_SEED;
	unsigned live = 0;
	for (i = 0; i < GS_TRI_SETUP_WORDS; ++i) {
		uint32_t word = w[i];
		if (i == GS_TRI_CULL) {
			i += GS_TRI_CULL_WORDS;
			word = w[i];
		}
		if (live < sizeof(gsTriSetupLive) / sizeof(*gsTriSetupLive) && gsTriSetupLive[live].at == i) {
			word &= gsTriSetupLive[live++].mask;
		}
		h = gsSigStep(h, word);
	}
	const bool shaded = w[GS_TRI_CULL] == 0xE93400E0u;
	if (h != GS_TRI_SETUP_SIG || gsSig32(&w[GS_TRI_CULL], GS_TRI_CULL_WORDS) != (shaded ? GS_TRI_SHADE_SIG : GS_TRI_CULL_SIG)) {
		return false;
	}
	h = GS_SIG_SEED;
	live = 0;
	for (i = 0; i < GS_TRI_TAIL_WORDS; ++i) {
		uint32_t word = t[i];
		if (live < sizeof(gsTriTailLive) / sizeof(*gsTriTailLive) && gsTriTailLive[live].at == i) {
			word &= gsTriTailLive[live++].mask;
		}
		h = gsSigStep(h, word);
	}
	// (Its other branches: back to the setup's start and to its last part.)
	const uint32_t to1 = tail + 4 + 8 + (uint32_t) ((int32_t) (t[1] << 8) >> 6), to5 = tail + 0x14 + 8 + (uint32_t) ((int32_t) (t[5] << 8) >> 6);
	const uint32_t to19 = tail + 0x4C + 8 + (uint32_t) ((int32_t) (t[19] << 8) >> 6);
	const struct GBAMemory* m = &gba->memory;
	if (h != GS_TRI_TAIL_SIG || to1 != (uint32_t) start || to5 != (uint32_t) start || to19 != (uint32_t) start + GS_TRI_TAIL_BACK ||
	    m->waitstatesNonseq32[GBA_REGION_EWRAM] > 5 || m->waitstatesSeq32[GBA_REGION_EWRAM] > 5 ||
	    m->waitstatesNonseq32[GBA_REGION_ROM0] > 5 || m->waitstatesSeq32[GBA_REGION_ROM0] > 5) {
		return false;
	}
	if (!_triSetup(cpu, gba, pc, base + (uint32_t) start, base + tail, tail - (uint32_t) start + GS_TRI_TAIL_WORDS * 4, shaded)) {
		return false;
	}
	// (Up to 0x400 bytes, checked above; the run kept clear of it.)
	gsTriSeen.setup = true;
	gsTriSeen.rows = false;
	gsTriSeen.fresh = 2;
	gsTriSeen.shaded = shaded;
	gsTriSeen.start = start;
	gsTriSeen.tail = tail;
	gsTriSeen.words = (tail - (uint32_t) start) / 4 + GS_TRI_TAIL_WORDS;
	memcpy(gsTriSeen.copy, w, gsTriSeen.words * 4);
	++gsTriSetups;
	return true;
}

// The cycles the setup needs before the event, by its entry (_triSetup's own checks).
static int32_t _triSetupRoom(uint32_t op) {
	switch (op) {
	case 0xE8B00608u:
		return 163;
	case 0xE1B03846u:
		return 5;
	case 0xE92D0803u:
		return 74;
	case 0xE2090CFFu:
		return 84;
	case 0xE0730847u:
		return 103;
	case 0xE59D4018u:
		return 36;
	default:
		return 69; // cmp r3, #canvas
	}
}

// One after the other, setup and rows, up to the event.
static bool _triChain(struct ARMCore* cpu, bool setup) {
	// (No part of it takes less: most calls near an event end here.)
	if (cpu->nextEvent - cpu->cycles < (setup ? _triSetupRoom(cpu->prefetch[0]) : 20)) {
		return false;
	}
	gsTriSeen.fresh = 0;
	bool any = false;
	while (true) {
		_triSeenCheck((const struct GBA*) cpu->master, setup);
		if (!(setup ? _triSetupJump(cpu) : _triRowsJump(cpu))) {
			break;
		}
		any = true;
		const uint32_t op = cpu->prefetch[0];
		setup = (op & ~0xC0u) == 0xE3530000u;
		if (!setup && op != 0xE1B0A1C3u) {
			break;
		}
	}
	return any;
}

__attribute__((noinline)) bool gsTryGs2TriSetupJump(struct ARMCore* cpu) {
	return _triChain(cpu, true);
}

__attribute__((noinline)) bool gsTryGs2TriJump(struct ARMCore* cpu) {
	return _triChain(cpu, false);
}

static int32_t _vramStoreCost(struct GsNative* b, struct ARMCore* cpu, struct GBA* gba, int32_t start, int count);
static void _vramStore(struct GsNative* b, struct GBA* gba, uint32_t address, int first, int count, int32_t cost);

/* The library's tile gatherer: a picture's rows, `r1` + 8 bytes apart, copied
 * as 8bpp tiles (64 bytes) one after another at r3. Whole tiles from the head
 * of its loop (ldm r0, {r4, r5} / add r0, r0, r1), into RAM or VRAM.
 */
#define GS_TILES_WORDS 21
unsigned gsTilesDone = 0;
__attribute__((noinline)) bool gsTryTileGatherJump(struct ARMCore* cpu) {
	struct GBA* gba = (struct GBA*) cpu->master;
	const uint32_t pc = cpu->gprs[ARM_PC] - WORD_SIZE_ARM;
	const uint32_t off = pc & (GBA_SIZE_IWRAM - 1);
	if (!gsnIwram(pc) || (pc & 3) || off > GBA_SIZE_IWRAM - GS_TILES_WORDS * 4 || !gsnUsable(cpu, gba)) {
		return false;
	}
	const uint32_t* w = &((const uint32_t*) gba->memory.iwram)[off >> 2];
	if (w[18] != 0xE25CC008u || cpu->prefetch[0] != w[0] || cpu->prefetch[1] != w[1] || gsSig32(w, GS_TILES_WORDS) != 0x386F31BAu) {
		return false;
	}
#ifdef GS_PERF_LOG
	extern uint32_t gsNatMask;
	if (!((gsNatMask >> 31) & 1)) {
		return false;
	}
#endif
	struct GsNative b;
	gsnBegin(&b, cpu, gba);
	uint32_t* r = b.r;
	const uint32_t step = r[1], toRegion = r[3] >> BASE_OFFSET;
	const bool vram = toRegion == GBA_REGION_VRAM;
	const bool iw = gsnIwram(r[3]);
	if ((!vram && !gsnRam(r[3])) || ((r[0] | r[1] | r[3]) & 3) || step > 0x1000) {
		return false;
	}
	const uint32_t toMask = (iw ? GBA_SIZE_IWRAM : GBA_SIZE_EWRAM) - 1;
	uint8_t* ram = iw ? (uint8_t*) gba->memory.iwram : (uint8_t*) gba->memory.wram;
	const int32_t store = vram ? 0 : _blockWait(&b, r[3], 8);
	unsigned done = 0;
	bool more = true;
	while (more) {
		uint32_t from = r[0], to = r[3];
		// (The rows within one memory; the tile whole in its own, clear of the code.)
		if (!_triReadable(gba, from, 8 * (8 + (int) step)) || (to >> BASE_OFFSET) != toRegion ||
		    (vram ? (to & 0x1FFFF) + 63 >= 0x10000 : (to & toMask) + 63 > toMask) ||
		    (iw && (to & toMask) + 64 > off && (to & toMask) < off + GS_TILES_WORDS * 4)) {
			break;
		}
		const int32_t load = 4 * (_blockWait(&b, from, 2) + 1 + b.p);
		const int32_t first = vram ? _vramStoreCost(&b, cpu, gba, b.cycles + load, 8) : store;
		const int32_t second = vram ? _vramStoreCost(&b, cpu, gba, b.cycles + 2 * load + first, 8) : store;
		const int32_t cost = 2 * load + first + second + 3 * b.p;
		if (b.cycles + cost + b.branch > cpu->nextEvent) {
			break;
		}
		int half, i;
		for (half = 0; half < 2; ++half) {
			for (i = 0; i < 4; ++i) {
				r[4 + 2 * i] = _triRead(gba, from);
				r[5 + 2 * i] = _triRead(gba, from + 4);
				from += step;
			}
			if (vram) {
				int32_t now = b.cycles;
				_vramStore(&b, gba, to, 4, 8, 0);
				b.cycles = now;
			} else {
				memcpy(&ram[to & toMask], &r[4], 32);
			}
			to += 32;
		}
		from += 8;
		r[3] = to;
		b.cycles += cost;
		r[12] = gsnSubs(&b, r[12], 8);
		more = !b.z && b.n == b.v;
		if (more) {
			from -= step << 3;
			b.cycles += b.branch;
		}
		r[0] = from;
		++done;
	}
	if (!done) {
		return false;
	}
	gsIwramWriteGen += iw;
	gsnEnd(&b, cpu, more ? pc : pc + GS_TILES_WORDS * 4);
	gsTilesDone += done;
	return true;
}

/* The Lost Age's texture decoder: the 64-pixel-wide sheets its battle
 * animations load, each pixel a 2 to 10 bit code (the same, a step up or down,
 * or a new 7-bit value) read from halfwords, written as tiles of 8 columns.
 * Entered at any pixel's decoding (and ip, r3, #7 / ldr pc, [pc, ip, lsl #2]:
 * its jump table is relocated by the routine itself, checked here); it stops
 * at one, at a word's store the next event comes before, or after the last.
 */
#define GS_DELTA_BACK 0x90 // the loop's first word, before the decoding
#define GS_DELTA_LOOP 32
#define GS_DELTA_CASES 0x4C
#define GS_DELTA_CASE_WORDS 68
#define GS_DELTA_SIG 0xB3580D69u
unsigned gsDeltaPixels = 0;
// By a code's low byte: its length (4 bits), its cycles (5) and its step (7, signed).
static uint16_t gsDeltaCodes[256];

static void _deltaInit(void) {
	int i;
	for (i = 0; i < 256; ++i) {
		int len, ops, step = 0;
		switch (i & 7) {
		case 0:
		case 4:
			len = 2;
			ops = 2;
			break;
		case 1:
		case 5:
			len = 4;
			ops = 5;
			step = 1 + ((i >> 3) & 1);
			break;
		case 3:
		case 7:
			len = 6;
			ops = 5;
			step = 3 + ((i >> 3) & 7);
			break;
		case 2:
			len = 8;
			ops = 7;
			step = 11 + (i >> 4);
			if (i & 8) {
				step = -step;
			}
			break;
		default:
			len = 10;
			ops = 4;
			break;
		}
		if ((i & 5) == 5) {
			step = -step;
		}
		// (The jump to the case is 6 cycles, the return 3.)
		gsDeltaCodes[i] = len | (ops + 9) << 4 | (step & 0x7F) << 9;
	}
}

__attribute__((noinline)) bool gsTryGs2DeltaJump(struct ARMCore* cpu) {
	struct GBA* gba = (struct GBA*) cpu->master;
	const uint32_t pc = cpu->gprs[ARM_PC] - WORD_SIZE_ARM;
	const uint32_t off = pc & (GBA_SIZE_IWRAM - 1);
	if (!gsnIwram(pc) || (pc & 3) || off < GS_DELTA_BACK || off > GBA_SIZE_IWRAM - GS_DELTA_CASES - GS_DELTA_CASE_WORDS * 4 || !gsnUsable(cpu, gba)) {
		return false;
	}
#ifdef GS_PERF_LOG
	extern uint32_t gsNatMask;
	if (!((gsNatMask >> 27) & 1)) {
		return false;
	}
#endif
	struct GsNative b;
	gsnBegin(&b, cpu, gba);
	uint32_t* r = b.r;
	// Which of a row's eight pixels, by where it returns to.
	const uint32_t back = r[14] - (pc - 0x84);
	uint32_t at = back >= 0x28 ? back - 8 : back;
	const uint32_t fromRegion = r[0] >> BASE_OFFSET;
	if (b.p != 1 || b.ns || b.branch != 2 || (at & 7) || at >= 0x40 || back == 0x20 || r[2] > 15 || r[11] != 7 || (r[0] & 1) || (r[1] & 3)) {
		return false;
	}
	const uint8_t* from;
	uint32_t fromOff, fromSize;
	if (fromRegion == GBA_REGION_EWRAM) {
		from = (const uint8_t*) gba->memory.wram;
		fromOff = r[0] & (GBA_SIZE_EWRAM - 1);
		fromSize = GBA_SIZE_EWRAM;
	} else if (fromRegion >= GBA_REGION_ROM0 && fromRegion <= GBA_REGION_ROM2) {
		from = (const uint8_t*) gba->memory.rom;
		fromOff = r[0] & (GBA_SIZE_ROM0 - 1);
		fromSize = gba->memory.romSize;
	} else {
		return false;
	}
	const uint32_t* w = &((const uint32_t*) gba->memory.iwram)[off >> 2];
	static const uint8_t cases[8] = { 0x4C, 0x68, 0x84, 0xB8, 0x4C, 0x90, 0x9C, 0xE0 };
	uint32_t h = GS_SIG_SEED;
	int i;
	for (i = 0; i < 8; ++i) {
		// (Cases 2 and 6 are past a byte.)
		if (w[3 + i] - pc != cases[i] + ((i & 3) == 2 ? (i == 2 ? 0x84u : 0x9Cu) : 0)) {
			return false;
		}
	}
	for (i = 0; i < GS_DELTA_LOOP; ++i) {
		h = gsSigStep(h, w[i - GS_DELTA_BACK / 4]);
	}
	h = gsSigStep(h, w[0]);
	h = gsSigStep(h, w[1]);
	for (i = 0; i < GS_DELTA_CASE_WORDS; ++i) {
		h = gsSigStep(h, w[GS_DELTA_CASES / 4 + i]);
	}
	if (h != GS_DELTA_SIG) {
		return false;
	}
	if (UNLIKELY(!gsDeltaCodes[0])) {
		_deltaInit();
	}
	const uint16_t* const codes = gsDeltaCodes;
	const int32_t refill = 7 + gba->memory.waitstatesNonseq16[fromRegion];
	const bool vram = (r[1] >> BASE_OFFSET) == GBA_REGION_VRAM;
	// The most a pixel can take with what follows it (up to the store), and four of them.
	const int32_t most = 16 + refill + 4;
	const int32_t most4 = 4 * most;
	const int32_t ne = cpu->nextEvent;
	int32_t cycles = b.cycles;
	uint32_t fromAt = fromOff;
	uint32_t to = r[1], left = r[2], bits = r[3], value = r[5], word = r[6];
	const uint32_t tint = r[10];
	uint32_t was = 0, half = 0, m = 0, n = 0;
	bool refilled = false;
	unsigned done = 0;
	uint32_t stop = pc;
	at >>= 3;
// One pixel's code: `was` and `half` say afterwards what ip holds.
#define GS_DELTA_PIXEL() do { \
		was = bits; \
		uint32_t e = codes[bits & 0xFF]; \
		if (UNLIKELY((bits & 7) == 6)) { \
			value = (bits << 22) & 0xFE000000u; \
		} \
		value += (e >> 9) << 25; \
		n = e & 15; \
		cycles += (e >> 4) & 31; \
		bits >>= n; \
		m = left; \
		left -= n; \
		refilled = false; \
		if ((int32_t) left < 0) { \
			LOAD_16(half, fromAt, from); \
			fromAt += 2; \
			left += 16; \
			bits |= half << left; \
			cycles += refill; \
			refilled = true; \
		} \
	} while (0)
	while (true) {
		// (Within its memories.)
		if (UNLIKELY(fromAt + 8 > fromSize || (vram ? to - GBA_BASE_VRAM >= 0x10000 : (to >> BASE_OFFSET) != GBA_REGION_EWRAM))) {
			break;
		}
		if (!(at & 3) && cycles + most4 <= ne) {
			GS_DELTA_PIXEL();
			word = value >> 25;
			GS_DELTA_PIXEL();
			word |= value >> 17;
			GS_DELTA_PIXEL();
			word |= value >> 9;
			GS_DELTA_PIXEL();
			cycles += 3 * 4;
			at += 3;
			done += 4;
		} else if (cycles + most <= ne) {
			GS_DELTA_PIXEL();
			++done;
			if ((at & 3) != 3) {
				uint32_t part = value >> (25 - 8 * (at & 3));
				word = at & 3 ? word | part : part;
				cycles += 4;
				++at;
				continue;
			}
		} else {
			break;
		}
		// A word's last pixel.
		word = (word | value >> 1) + tint;
		cycles += 2;
		const int32_t store = !vram ? 2 + b.ew32 : LIKELY(!gba->video.stallMask) ? 3 : _vramStoreCost(&b, cpu, gba, cycles, 1);
		if (cycles + store + 17 > ne) {
			stop = pc - (at == 3 ? 0x64 : 0x3C);
			break;
		}
		cycles += store;
		if (vram) {
			r[6] = word;
			_vramStore(&b, gba, to, 6, 1, 0);
		} else {
			STORE_32(word, to & (GBA_SIZE_EWRAM - 4), gba->memory.wram);
		}
		if (at == 3) {
			to += 4;
			cycles += 3;
			at = 4;
			continue;
		}
		to += 60;
		at = 0;
		n = 1;
		m = r[7]--;
		if (m != 1) {
			cycles += 7;
			continue;
		}
		to += 8 - 2048;
		m = r[8]--;
		if (m != 1) {
			r[7] = 32;
			cycles += 12;
			continue;
		}
		to += 2048 - 64;
		m = r[9]--;
		if (m != 1) {
			r[7] = 32;
			r[8] = 8;
			cycles += 17;
			continue;
		}
		cycles += 10;
		at = 7;
		stop = pc - GS_DELTA_BACK + GS_DELTA_LOOP * 4;
		break;
	}
#undef GS_DELTA_PIXEL
	if (!done) {
		return false;
	}
	gsnSubs(&b, m, n);
	r[0] += fromAt - fromOff;
	r[1] = to;
	r[2] = left;
	r[3] = bits;
	r[5] = value;
	r[6] = word;
	if (refilled) {
		r[12] = half;
	} else {
		switch (was & 7) {
		case 1:
		case 5:
			r[12] = (was & 8) + 8;
			break;
		case 3:
		case 7:
			r[12] = ((was >> 3) & 7) + 3;
			break;
		case 2:
			r[12] = ((was >> 4) & 15) + 11;
			if (was & 8) {
				r[12] = -r[12];
			}
			break;
		default:
			r[12] = was & 7;
			break;
		}
	}
	// (Where the next pixel returns to, or the last one did.)
	r[14] = pc - 0x84 + at * 8 + (at >= 4 ? 8 : 0);
	b.cycles = cycles;
	gsnEnd(&b, cpu, stop);
	gsDeltaPixels += done;
	return true;
}

/* Its plain triangles (one colour, Haures): the same rows without a texture.
 * Whole rows from their head (asrs r4, r3, #3) while they end by the event.
 */
#define GS_FLAT_WORDS 38
unsigned gsFlatRows = 0;
__attribute__((noinline)) bool gsTryGs2FlatJump(struct ARMCore* cpu) {
	struct GBA* gba = (struct GBA*) cpu->master;
	uint32_t pc = cpu->gprs[ARM_PC] - WORD_SIZE_ARM;
#ifdef GS_PERF_LOG
	extern uint32_t gsNatMask;
	if (!((gsNatMask >> 28) & 1)) {
		return false;
	}
#endif
	uint32_t off = pc & (GBA_SIZE_IWRAM - 1);
	if (!gsnIwram(pc) || (pc & 3) || off > GBA_SIZE_IWRAM - GS_FLAT_WORDS * 4 || !gsnUsable(cpu, gba)) {
		return false;
	}
	const uint32_t* w = &((const uint32_t*) gba->memory.iwram)[off >> 2];
	if (cpu->prefetch[0] != w[0] || cpu->prefetch[1] != w[1]) {
		return false;
	}
	uint32_t h = gsSig32(w, GS_FLAT_WORDS);
	const int log2w = h == 0xA2E64D1Eu ? 7 : h == 0xA2E64D04u ? 6 : 0;
	if (!log2w) {
		return false;
	}
	struct GsNative b;
	gsnBegin(&b, cpu, gba);
	uint32_t* r = b.r;
	const uint32_t base = r[14];
	if (!gsnRam(base) || (base & 0xFFFFFFu) > 0xFC0000u) {
		return false;
	}
	const bool iw = gsnIwram(base);
	uint8_t* ram = iw ? (uint8_t*) gba->memory.iwram : (uint8_t*) gba->memory.wram;
	const uint32_t ramMask = (iw ? GBA_SIZE_IWRAM : GBA_SIZE_EWRAM) - 1;
	const int32_t p = b.p, br = b.branch, ne = cpu->nextEvent;
	const int32_t texel = p + b.ns + 1 + (iw ? 0 : b.ew16) + 2 * p;
	const int32_t width = 1 << log2w;
	const uint32_t dx = r[12], dw = r[0], limit = r[7];
	uint32_t y = r[3], xa = r[5], xb = r[6];
	uint32_t n = r[10], x = r[9], r2 = r[2];
	unsigned rows = 0;
	bool more = true;
	while (more) {
		int32_t cost;
		uint32_t sl = n, r9 = x, dst = r2, pos = 0;
		unsigned draw = 0;
		if ((int32_t) y < 0) {
			cost = 2 * p + br;
		} else {
			int32_t a = _asr32(xa, 16), z = _asr32(xb, 16);
			int32_t count = a - z;
			int32_t left = a;
			if (count > 0) {
				left = z;
			} else {
				count = -count;
			}
			sl = count;
			r9 = left;
			if ((left >> log2w) > 0) {
				cost = 8 * p + br;
			} else {
				if (left < 0) {
					count += left;
					left = 0;
				}
				sl = count;
				r9 = left;
				int32_t right = left + count;
				if (right <= 0) {
					cost = 12 * p + br;
				} else {
					if (right > width) {
						count -= right - width;
					}
					sl = count;
					if (count <= 0) {
						cost = 16 * p + br;
					} else {
						draw = count;
						pos = left;
						dst = base + ((y & 7) << 3) + ((uint32_t) _asr32(y, 3) << (log2w + 3));
						unsigned pairs = (draw + 1) >> 1;
						cost = 25 * p + (draw & 1 ? br : 0) + draw * texel + pairs * 2 * p + (pairs - 1) * br;
					}
				}
			}
		}
		uint32_t next = y + 1;
		more = next != (uint32_t) _asr32(limit, 16);
		cost += 5 * p + (more ? br : 0);
		if (b.cycles + cost > ne) {
			break;
		}
		if (draw) {
			uint32_t o = dst & ramMask;
			if ((dst >> BASE_OFFSET) != (base >> BASE_OFFSET) || o + (8u << log2w) > ramMask ||
			    (iw && o + (8u << log2w) > off && o < off + GS_FLAT_WORDS * 4)) {
				break;
			}
			uint8_t* line = &ram[o];
			unsigned k;
			for (k = 0; k < draw; ++k, ++pos) {
				line[((pos & ~7u) << 3) | (pos & 7)] = r[1];
			}
			// The loop's own x, the pixel in a tile on top; two less a pass.
			r9 = (pos & ~7u) | (pos << 29);
			sl = draw & 1 ? (uint32_t) -1 : 0;
		}
		b.cycles += cost;
		r2 = dst;
		x = r9;
		n = sl;
		xa += dx;
		xb += dw;
		y = next;
		++rows;
	}
	if (!rows) {
		return false;
	}
	bool last = y == (uint32_t) _asr32(limit, 16);
	r[2] = r2;
	r[3] = y;
	r[4] = gsnSubs(&b, y, (uint32_t) _asr32(limit, 16));
	r[5] = xa;
	r[6] = xb;
	r[9] = x;
	r[10] = n;
	gsIwramWriteGen += iw;
	gsnEnd(&b, cpu, last ? pc + GS_FLAT_WORDS * 4 : pc);
	gsFlatRows += rows;
	return true;
}
/* The Lost Age's effects fade their canvas's trails: 32 bytes at a time
 * copied to r1 (BG tiles in VRAM, or RAM) and halved in place (each word lsr #1, masked with ip), run
 * from the stack, two equal halves a pass. Entered at a half's ldm, wherever
 * it is; both halves and the loop checked. Or faded to 3/4 (each word
 * adds w, w, w lsl #1; andne w, ip, w lsr #2: two instructions a word).
 */
#define GS_HALVE_WORDS 11
#define GS_FADE34_WORDS 19
unsigned gsHalveBlocks = 0;
__attribute__((noinline)) bool gsTryGs2HalveJump(struct ARMCore* cpu) {
	struct GBA* gba = (struct GBA*) cpu->master;
	uint32_t pc = cpu->gprs[ARM_PC] - WORD_SIZE_ARM;
	uint32_t off = pc & (GBA_SIZE_IWRAM - 1);
	if (!gsnIwram(pc) || (pc & 3) || off < GS_FADE34_WORDS * 4 || off > GBA_SIZE_IWRAM - 41 * 4 || !gsnUsable(cpu, gba)) {
		return false;
	}
	const uint32_t* w = &((const uint32_t*) gba->memory.iwram)[off >> 2];
	const bool fade34 = w[3] == 0x100C3123u; // andne r3, ip, r3, lsr #2
	const int words = fade34 ? GS_FADE34_WORDS : GS_HALVE_WORDS;
	int half = w[words] == 0xE1500002u; // cmp r0, r2
	const uint32_t* first = half ? w - words : w;
	int i;
	if (cpu->prefetch[0] != w[0] || cpu->prefetch[1] != w[1] ||
	    gsSig32(first, 2 * words + 2) != (fade34 ? 0xD3A920BDu : 0x9D9F3844u)) {
		return false;
	}
	const uint32_t codeSize = (2 * words + 2) * 4;
	const int alu = fade34 ? 16 : 8;
	struct GsNative b;
	gsnBegin(&b, cpu, gba);
	uint32_t* r = b.r;
	const bool vram = (r[1] >> BASE_OFFSET) == GBA_REGION_VRAM;
	if (!gsnRam(r[0]) || (!vram && !gsnRam(r[1])) || ((r[0] | r[1]) & 3)) {
		return false;
	}
	const uint32_t code = (uint32_t) ((const uint8_t*) first - (const uint8_t*) gba->memory.iwram);
	const bool in0 = gsnIwram(r[0]), in1 = gsnIwram(r[1]);
	const uint32_t mask0 = (in0 ? GBA_SIZE_IWRAM : GBA_SIZE_EWRAM) - 1, mask1 = (in1 ? GBA_SIZE_IWRAM : GBA_SIZE_EWRAM) - 1;
	uint8_t* ram0 = in0 ? (uint8_t*) gba->memory.iwram : (uint8_t*) gba->memory.wram;
	uint8_t* ram1 = in1 ? (uint8_t*) gba->memory.iwram : (uint8_t*) gba->memory.wram;
	const int32_t load = _blockWait(&b, r[0], 8) + 1, store0 = _blockWait(&b, r[0], 8), store1 = vram ? 0 : _blockWait(&b, r[1], 8);
	const uint32_t ip = r[12], region0 = r[0] >> BASE_OFFSET, region1 = r[1] >> BASE_OFFSET;
	uint32_t at0 = r[0], at1 = r[1];
	uint32_t* v = &r[3];
	unsigned blocks = 0;
	while (true) {
		// (Its start decides how long the PPU holds a VRAM store.)
		int32_t copy = vram ? _vramStoreCost(&b, cpu, gba, b.cycles + load, 8) : store1;
		int32_t cost = load + copy + alu * b.p + store0;
		if (b.cycles + cost + 2 * b.p + b.branch > cpu->nextEvent) {
			break;
		}
		uint32_t o0 = at0 & mask0, o1 = at1 & mask1;
		if ((at0 >> BASE_OFFSET) != region0 || (at1 >> BASE_OFFSET) != region1 || o0 > mask0 - 31 ||
		    (vram ? (at1 & 0x1FFFF) + 31 >= 0x10000 : o1 > mask1 - 31) ||
		    (in0 && o0 + 32 > code && o0 < code + codeSize) || (in1 && o1 + 32 > code && o1 < code + codeSize)) {
			break;
		}
		const uint32_t* from = (const uint32_t*) &ram0[o0];
		uint32_t* to = (uint32_t*) &ram1[o1];
		for (i = 0; i < 8; ++i) {
			v[i] = from[i];
		}
		const uint32_t last = v[7];
		if (vram) {
			int32_t now = b.cycles;
			_vramStore(&b, gba, at1, 3, 8, 0);
			b.cycles = now;
		}
		for (i = 0; i < 8; ++i) {
			if (!vram) {
				to[i] = v[i];
			}
			v[i] = ip & (fade34 ? (v[i] + (v[i] << 1)) >> 2 : v[i] >> 1);
		}
		if (fade34) {
			// (The flags, for a stop between halves: the last word's adds.)
			uint32_t x = last, d = x + (x << 1);
			b.n = d >> 31;
			b.z = !d;
			b.c = d < x;
			b.v = (~(x ^ (x << 1)) & (x ^ d)) >> 31;
		}
		uint32_t* back = (uint32_t*) &ram0[o0];
		for (i = 0; i < 8; ++i) {
			back[i] = v[i];
		}
		at0 += 32;
		at1 += 32;
		b.cycles += cost;
		++blocks;
		if (!half) {
			half = 1;
			continue;
		}
		half = 0;
		gsnSubs(&b, at0, r[2]);
		gsnBranch(&b, !b.z);
		b.cycles += b.p;
		if (b.z) {
			half = 2;
			break;
		}
	}
	if (!blocks) {
		return false;
	}
	r[0] = at0;
	r[1] = at1;
	++gsIwramWriteGen;
	gsnEnd(&b, cpu, pc - (uint32_t) ((const uint8_t*) w - (const uint8_t*) first) + (half == 2 ? codeSize : (uint32_t) half * words * 4));
	gsHalveBlocks += blocks;
	return true;
}

/* Another of its trails: 32 bytes a pass copied from r0 to r2 (BG tiles in
 * VRAM, or RAM), then each of their bytes darkened by r1's, down to 0, in
 * place (ip: 0x01010101). Whole passes from their ldm.
 */
#define GS_DARKEN_WORDS 37
unsigned gsDarkenPasses = 0;
__attribute__((noinline)) bool gsTryGs2DarkenJump(struct ARMCore* cpu) {
	struct GBA* gba = (struct GBA*) cpu->master;
	const uint32_t pc = cpu->gprs[ARM_PC] - WORD_SIZE_ARM;
	const uint32_t off = pc & (GBA_SIZE_IWRAM - 1);
	if (!gsnIwram(pc) || (pc & 3) || off > GBA_SIZE_IWRAM - GS_DARKEN_WORDS * 4 || !gsnUsable(cpu, gba)) {
		return false;
	}
	const uint32_t* w = &((const uint32_t*) gba->memory.iwram)[off >> 2];
	if (cpu->prefetch[0] != w[0] || cpu->prefetch[1] != w[1] || gsSig32(w, GS_DARKEN_WORDS) != 0x6F14CDD7u) {
		return false;
	}
	struct GsNative b;
	gsnBegin(&b, cpu, gba);
	uint32_t* r = b.r;
	const uint32_t region0 = r[0] >> BASE_OFFSET, region2 = r[2] >> BASE_OFFSET;
	const bool vram = region2 == GBA_REGION_VRAM, in0 = gsnIwram(r[0]), in2 = gsnIwram(r[2]);
	if (!gsnRam(r[0]) || (!vram && !gsnRam(r[2])) || ((r[0] | r[2]) & 3)) {
		return false;
	}
	const uint32_t mask0 = (in0 ? GBA_SIZE_IWRAM : GBA_SIZE_EWRAM) - 1, mask2 = (in2 ? GBA_SIZE_IWRAM : GBA_SIZE_EWRAM) - 1;
	uint8_t* ram0 = in0 ? (uint8_t*) gba->memory.iwram : (uint8_t*) gba->memory.wram;
	uint8_t* ram2 = in2 ? (uint8_t*) gba->memory.iwram : (uint8_t*) gba->memory.wram;
	const int32_t back = _blockWait(&b, r[0], 8), load = back + 1, store2 = vram ? 0 : _blockWait(&b, r[2], 8);
	const uint32_t less = r[1], ones = r[12];
	unsigned passes = 0;
	bool more = true;
	while (more) {
		const uint32_t o0 = r[0] & mask0, o2 = r[2] & mask2;
		const int32_t cost = load + (vram ? _vramStoreCost(&b, cpu, gba, b.cycles + load, 8) : store2) + 32 * b.p + back + 2 * b.p;
		if (b.cycles + cost + b.branch > cpu->nextEvent) {
			break;
		}
		if ((r[0] >> BASE_OFFSET) != region0 || (r[2] >> BASE_OFFSET) != region2 || o0 > mask0 - 31 ||
		    (vram ? (r[2] & 0x1FFFF) + 31 >= 0x10000 : o2 > mask2 - 31) ||
		    (in0 && o0 + 32 > off && o0 < off + GS_DARKEN_WORDS * 4) || (in2 && o2 + 32 > off && o2 < off + GS_DARKEN_WORDS * 4)) {
			break;
		}
		int i;
		memcpy(&r[4], &ram0[o0], 32);
		if (vram) {
			int32_t now = b.cycles;
			_vramStore(&b, gba, r[2], 4, 8, 0);
			b.cycles = now;
		} else {
			memcpy(&ram2[o2], &r[4], 32);
		}
		uint32_t keep = 0;
		for (i = 4; i < 12; ++i) {
			uint32_t v = r[i] + less;
			keep = ones & (v >> 7);
			keep = (keep << 7) - keep;
			r[i] = v & keep;
		}
		r[14] = keep;
		memcpy(&ram0[o0], &r[4], 32);
		r[0] += 32;
		r[2] += 32;
		b.cycles += cost;
		gsnSubs(&b, r[0], r[3]);
		more = !b.z;
		b.cycles += more ? b.branch : 0;
		++passes;
	}
	if (!passes) {
		return false;
	}
	++gsIwramWriteGen;
	gsnEnd(&b, cpu, more ? pc : pc + GS_DARKEN_WORDS * 4);
	gsDarkenPasses += passes;
	return true;
}

/* The Lost Age's mixer, voices at their own pitch (0x03000C78): four 8-bit
 * samples a pass, one word from r3 (`sl` holds the one read ahead), each
 * times fp added to a word of the mix at r5.
 */
#define GS2_MIX4_WORDS 16
unsigned gsMix4Passes = 0;
__attribute__((noinline)) bool gsTryGs2Mix4Jump(struct ARMCore* cpu) {
	struct GBA* gba = (struct GBA*) cpu->master;
	uint32_t pc = cpu->gprs[ARM_PC] - WORD_SIZE_ARM;
	uint32_t off = pc & (GBA_SIZE_IWRAM - 1);
	if (!gsHleMixOutEnabled || !gsnIwram(pc) || (pc & 3) || off > GBA_SIZE_IWRAM - GS2_MIX4_WORDS * 4 || cpu->prefetch[1] != 0xE1B06C0Au ||
	    !gsnUsable(cpu, gba) || !_sigAt(gba, pc, GS_SIG(GS2_MIX4_WORDS, 0x1F575E08u))) {
		return false;
	}
	struct GsNative b;
	gsnBegin(&b, cpu, gba);
	uint32_t* r = b.r;
	const uint32_t mixRegion = r[5] >> BASE_OFFSET, region = r[3] >> BASE_OFFSET;
	if (!gsnRam(r[5]) || ((r[3] | r[5]) & 3) || (!gsnRam(r[3]) && region - GBA_REGION_ROM0 > GBA_REGION_ROM2_EX - GBA_REGION_ROM0)) {
		return false;
	}
	const bool in = gsnIwram(r[5]);
	const uint32_t mixMask = (in ? GBA_SIZE_IWRAM : GBA_SIZE_EWRAM) - 1;
	uint8_t* mix = in ? (uint8_t*) gba->memory.iwram : (uint8_t*) gba->memory.wram;
	const uint8_t* from = gsnIwram(r[3]) ? (const uint8_t*) gba->memory.iwram : gsnRam(r[3]) ? (const uint8_t*) gba->memory.wram : (const uint8_t*) gba->memory.rom;
	const uint32_t fromSize = gsnIwram(r[3]) ? GBA_SIZE_IWRAM : gsnRam(r[3]) ? GBA_SIZE_EWRAM : gba->memory.romSize;
	const uint32_t fromMask = gsnIwram(r[3]) ? GBA_SIZE_IWRAM - 1 : gsnRam(r[3]) ? GBA_SIZE_EWRAM - 1 : GBA_SIZE_ROM0 - 1;
	const int32_t fixed = 2 * _blockWait(&b, r[5], 4) + 1 + _blockWait(&b, r[3], 1) + 1 + 8 * b.p + b.p;
	const int32_t mla = 2 + b.ns; // over a multiply skipped for a zero sample
	const int32_t most = fixed + 4 * (b.p + mla) + b.branch;
	const uint32_t volume = r[11];
	uint32_t at = r[5], src = r[3], sample = r[10], left = r[14], s = r[6];
	uint32_t m[4] = { 0 };
	unsigned passes = 0;
	while (b.cycles + most <= cpu->nextEvent) {
		uint32_t o = at & mixMask, q = src & fromMask;
		if ((at >> BASE_OFFSET) != mixRegion || (src >> BASE_OFFSET) != region || o > mixMask - 15 || q + 4 > fromSize ||
		    (in && o + 16 > off && o < off + GS2_MIX4_WORDS * 4)) {
			break;
		}
		uint32_t* to = (uint32_t*) &mix[o];
		b.cycles += fixed + 4 * b.p;
		int i;
		for (i = 0; i < 4; ++i) {
			m[i] = to[i];
			s = (uint32_t) (int32_t) (int8_t) (sample >> (8 * i));
			if (s) {
				m[i] += volume * s;
				b.cycles += mla;
			}
		}
		// (The next word is read before the mix is written.)
		sample = *(const uint32_t*) &from[q];
		src += 4;
		for (i = 0; i < 4; ++i) {
			to[i] = m[i];
		}
		at += 16;
		++passes;
		left = gsnSubs(&b, left, 1);
		if (b.z) {
			break;
		}
		b.cycles += b.branch;
	}
	if (!passes) {
		return false;
	}
	bool done = !left;
	r[0] = m[0];
	r[1] = m[1];
	r[7] = m[2];
	r[9] = m[3];
	r[3] = src;
	r[5] = at;
	r[6] = s;
	r[10] = sample;
	r[14] = left;
	gsIwramWriteGen += in;
	gsnEnd(&b, cpu, done ? pc + GS2_MIX4_WORDS * 4 : pc);
	gsMix4Passes += passes;
	return true;
}
// Called before every ARM-mode step (arm.c), after gsTryBlendJump.
__attribute__((noinline)) bool gsTryMixOutJump(struct ARMCore* cpu) {
	uint32_t op = cpu->prefetch[0];
	uint32_t pc = cpu->gprs[ARM_PC] - WORD_SIZE_ARM;
	// The channel mixing loop: GS1's at 0x03000920, at its head or anywhere
	// inside (where an event stopped it); The Lost Age's same loop at
	// 0x03000B48, at its head.
	uint32_t loop = pc - GS_MIXLOOP_PC < (19 * 4) ? GS_MIXLOOP_PC
	              : (op == 0xE0090C97u && pc == GS2_MIXLOOP_PC) ? GS2_MIXLOOP_PC : 0;
	if (loop) {
		struct GBA* gba = (struct GBA*) cpu->master;
		++gsMixLoopFail[5];
		if (!gsHleMixOutEnabled || !gsnUsable(cpu, gba) || !_sigAt(gba, loop, GS_SIG(19, 0xE1CD7F20u))) {
			++gsMixLoopFail[0];
			return false;
		}
		int idx = (pc - loop) >> 2;
		if (idx) {
			++gsMixLoopFail[6];
		}
		struct GsNative b;
		gsnBegin(&b, cpu, gba);
		int stop = _mixLoopSteps(&b, cpu, idx);
		if (stop == idx && b.cycles == cpu->cycles) {
			// Nothing run (an access or the blle right here): the interpreter's.
			++gsMixLoopFail[gsMixLoopWhy];
			return false;
		}
		if (stop < 19) {
			++gsMixLoopFail[gsMixLoopWhy];
		}
		gsnEnd(&b, cpu, stop == 19 ? loop + (GS_MIXLOOP_EXIT - GS_MIXLOOP_PC) : loop + 4 * stop);
		return true;
	}
	if (op == 0xE0090C97u) {
		if (pc == 0x030009A8u) {
			return gsTryGs2Mix8Jump(cpu); // the first sample of The Lost Age's 8-sample loop
		}
		return false;
	}
	bool inOut = pc - GS_MIXOUT_PC < (65 * 4);
	if (!inOut && op != 0xE0800002u) {
		return false;
	}
	struct GBA* gba = (struct GBA*) cpu->master;
	if (!gsHleMixOutEnabled || !gsnUsable(cpu, gba)) {
		return false;
	}
	struct GsNative b;
	if (inOut) {
		if (!_sigAt(gba, GS_MIXOUT_PC, GS_SIG(65, 0xA0C56653u)) ||
		    !_sigAt(gba, GS_MIXCLIP_PC, GS_SIG(28, 0x2CADD32Au))) {
			return false;
		}
		gsnBegin(&b, cpu, gba);
		int idx = (pc - GS_MIXOUT_PC) >> 2;
		unsigned passes = 0, steps = 0;
		uint32_t next;
		while (true) {
			uint32_t* r = b.r;
			if (!gsnIwram(r[0]) || (r[0] & 3) || (r[0] & (GBA_SIZE_IWRAM - 1)) > GBA_SIZE_IWRAM - 16 ||
			    !gsnRam(r[5]) || !gsnRam(r[5] + 0x633)) {
				next = GS_MIXOUT_PC + idx * 4;
				break;
			}
			if (!idx && b.cycles + _mixOutCost(&b) <= cpu->nextEvent) {
				_mixOutPass(&b);
				++passes;
				if (!gsnGt(&b)) {
					next = GS_MIXOUT_EXIT;
					break;
				}
				continue;
			}
			// Not whole: one instruction at a time, up to the event.
			int32_t before = b.cycles;
			int end = _mixOutSteps(&b, cpu, idx);
			if (b.cycles != before) {
				++steps;
			}
			if (end == -1) {
				next = GS_MIXOUT_CLIP_BRANCH;
				break;
			}
			if (end == 65) {
				++passes;
				if (!gsnGt(&b)) {
					next = GS_MIXOUT_EXIT;
					break;
				}
				idx = 0;
				continue;
			}
			next = GS_MIXOUT_PC + end * 4;
			break;
		}
		if (!passes && !steps) {
			return false;
		}
		gsnEnd(&b, cpu, next);
		gsMixOutPasses += passes;
		gsMixOutStepRuns += steps;
		return true;
	}
	if ((pc != GS_ISQRT_PC && pc != GS2_ISQRT_PC) || !_sigAt(gba, pc, GS_SIG(11, 0x3422C8B9u))) {
		return false;
	}
	gsnBegin(&b, cpu, gba);
	int32_t max = 2 * (b.p + b.ns + 4) + 8 * b.p + b.branch;
	unsigned rounds = 0;
	bool more = true;
	while (more && b.cycles + max <= cpu->nextEvent) {
		_isqrtRound(&b);
		++rounds;
		more = !b.z;
	}
	if (!rounds) {
		return false;
	}
	gsnEnd(&b, cpu, more ? pc : pc + (GS_ISQRT_EXIT - GS_ISQRT_PC));
	gsIsqrtRounds += rounds;
	return true;
}

/* The library's unsigned division core at 0x030003FC (reached from the
 * signed/unsigned divide and modulo entries at 0x03000380-0x030003F8):
 * r1 = dividend, r2 = divisor, r0 = 0 accumulates the quotient, r1 ends as
 * the remainder. Seven 4-bit groups from bit 28 down to bit 4, each
 *   rsbs r3, r2, r1, lsr #g; bcc next group
 *   4x (rsbs r3, r2, r1, lsr #s; orrcs r0, r0, #1 << s; subcs r1, r1, r2, lsl #s)
 * then "rsbs r3, r2, r1; bxcc lr" and the last four steps (s = 3..0) before
 * "bx lr". Run one instruction at a time like _mixOutSteps (stopping exactly
 * where the interpreter would for an event), entered anywhere in the core
 * (arm.c checks the PC range); the returning bx / bxcc is the interpreter's.
 */
#define GS_DIV_PC 0x030003FCu


unsigned gsDivCalls = 0;

// rsbs r3, r2, r1, lsr #s (flags of (r1 >> s) - r2).
static bool _divTest(struct GsNative* b, int s) {
	b->r[3] = gsnSubs(b, b->r[1] >> s, b->r[2]);
	b->cycles += b->p;
	return b->c;
}

#define GS_DIV_GROUPS 98 // 7 groups of 14 words
#define GS_DIV_RET 112 // bx lr

/* From word idx of the core: returns the word it stopped at (an event, the
 * bxcc taken at 99 or the bx at 112). A group is "rsbs; bcc next group"
 * then the steps rsbs / orrcs r0, r0, #1 << s / subcs r1, r1, r2, lsl #s.
 */
static int _divSteps(struct GsNative* b, struct ARMCore* cpu, int idx) {
	uint32_t* r = b->r;
	while (idx < GS_DIV_RET) {
		if (b->cycles >= cpu->nextEvent) {
			return idx;
		}
		int s, op;
		if (idx < GS_DIV_GROUPS) {
			int g = 28 - 4 * (idx / 14);
			int o = idx % 14;
			if (o == 0) {
				_divTest(b, g);
				++idx;
				continue;
			}
			if (o == 1) {
				bool skip = !b->c;
				gsnBranch(b, skip);
				idx += skip ? 13 : 1;
				continue;
			}
			s = g + 3 - (o - 2) / 3;
			op = (o - 2) % 3;
		} else if (idx == GS_DIV_GROUPS) {
			_divTest(b, 0);
			++idx;
			continue;
		} else if (idx == GS_DIV_GROUPS + 1) {
			// bxcc lr
			if (!b->c) {
				return idx;
			}
			b->cycles += b->p;
			++idx;
			continue;
		} else {
			s = 3 - (idx - GS_DIV_GROUPS - 2) / 3;
			op = (idx - GS_DIV_GROUPS - 2) % 3;
		}
		if (op == 0) {
			_divTest(b, s);
		} else {
			if (b->c) {
				if (op == 1) {
					r[0] |= 1u << s;
				} else {
					r[1] -= r[2] << s;
				}
			}
			b->cycles += b->p;
		}
		++idx;
	}
	return idx;
}

// Called (arm.c) anywhere in the core before its last bx.
__attribute__((noinline)) bool gsTryDivJump(struct ARMCore* cpu) {
	uint32_t pc = cpu->gprs[ARM_PC] - WORD_SIZE_ARM;
	struct GBA* gba = (struct GBA*) cpu->master;
	if (pc - GS_DIV_PC >= GS_DIV_RET * 4 || !gsHleMixOutEnabled || !gsnUsable(cpu, gba) ||
	    !_sigAt(gba, GS_DIV_PC, GS_SIG(113, 0xA1558BA4u))) {
		return false;
	}
	struct GsNative b;
	gsnBegin(&b, cpu, gba);
	int32_t before = b.cycles;
	int idx = _divSteps(&b, cpu, (pc - GS_DIV_PC) >> 2);
	if (b.cycles == before) {
		return false;
	}
	gsnEnd(&b, cpu, GS_DIV_PC + idx * 4);
	++gsDivCalls;
	return true;
}

/* The mixer's synthesized-wave loops, 4 samples a pass into the mix words
 * at r5 ({r0, r1, sl, lr}), r7 the phase stepping by r4 << 3, fp the
 * volume:
 *   0x03000CBC square:   cmp r7, r6; addcc/subcs X, X, fp, lsl #6; adds r7
 *   0x03000D28 (r2):     adds r7; rsb r9, ip, r7, lsr #24; lsl r6, r7, #1;
 *                        sub r9, r9, r6, lsr #27; adds r2, r9, r2, asr #1;
 *                        mlane X, fp, r2, X
 *   0x03000DA4 triangle: adds r7; rsbpl r9, r6, r7, asr #23;
 *                        submi r9, ip, r7, lsr #23; mla X, fp, r9, X
 * then stmia r5!, {r0, r1, sl, lr}; subs r8, r8, #4; bgt. Run one
 * instruction at a time like _mixOutSteps (stopping exactly where the
 * interpreter would for an event), entered anywhere in a loop (arm.c PC
 * range 0x03000CBC-0x03000DF0, the code checked from 0x03000CBC to
 * 0x03000DF4); the closing b to 0x0300096C is the interpreter's.
 */
#define GS_SYNTH_PC 0x03000CBCu
#define GS_SYNTH_SQUARE 0x03000CBCu
#define GS_SYNTH_RAMP 0x03000D28u
#define GS_SYNTH_TRI 0x03000DA4u


unsigned gsSynthSteps = 0;

static const uint8_t gsSynthRegs[4] = { 0, 1, 10, 14 };

// ldm r5, {r0, r1, sl, lr} / stmia r5!, {...}: gsnLoadMultiple's and
// gsnStoreMultiple's costs, into those registers.
static void _synthLdm(struct GsNative* b) {
	uint32_t address = b->r[5];
	int region = address >> BASE_OFFSET;
	int32_t wait = b->mem->waitstatesSeq32[region] - b->mem->waitstatesNonseq32[region] + 1;
	int i;
	for (i = 0; i < 4; ++i) {
		uint32_t a = address + i * 4;
		if (region == GBA_REGION_IWRAM) {
			LOAD_32(b->r[gsSynthRegs[i]], a & (GBA_SIZE_IWRAM - 4), b->mem->iwram);
			wait += 1;
		} else {
			LOAD_32(b->r[gsSynthRegs[i]], a & (GBA_SIZE_EWRAM - 4), b->mem->wram);
			wait += b->mem->waitstatesSeq32[GBA_REGION_EWRAM] + 1;
		}
	}
	b->cycles += b->p + b->ns + wait;
}

static void _synthStm(struct GsNative* b) {
	uint32_t address = b->r[5];
	int region = address >> BASE_OFFSET;
	int32_t wait = b->mem->waitstatesSeq32[region] - b->mem->waitstatesNonseq32[region];
	if (region == GBA_REGION_IWRAM) {
		++gsIwramWriteGen;
	}
	int i;
	for (i = 0; i < 4; ++i) {
		uint32_t a = address + i * 4;
		if (region == GBA_REGION_IWRAM) {
			STORE_32(b->r[gsSynthRegs[i]], a & (GBA_SIZE_IWRAM - 4), b->mem->iwram);
			wait += 1;
		} else {
			STORE_32(b->r[gsSynthRegs[i]], a & (GBA_SIZE_EWRAM - 4), b->mem->wram);
			wait += b->mem->waitstatesSeq32[GBA_REGION_EWRAM] + 1;
		}
	}
	b->cycles += b->p + b->ns + wait;
	b->r[5] = address + 16;
}

// adds r7, r7, r4, lsl #3
static inline void _synthStep(struct GsNative* b) {
	b->r[7] = gsnAdds(b, b->r[7], b->r[4] << 3);
	b->cycles += b->p;
}

// One loop from instruction idx; returns where it stopped (event), or -1
// after the loop's bgt fell through (pc then at the b after it).
static int _synthSteps(struct GsNative* b, struct ARMCore* cpu, int loop, int idx) {
	uint32_t* r = b->r;
	int32_t p = b->p;
	int n = loop == 1 ? 28 : 20;
	while (b->cycles < cpu->nextEvent) {
		if ((idx == 0 || idx == n - 3) && (!gsnRam(r[5]) || (r[5] & 3) || !gsnRam(r[5] + 15))) {
			return idx;
		}
		if (idx == n - 3) {
			_synthStm(b);
		} else if (idx == n - 2) {
			r[8] = gsnSubs(b, r[8], 4);
			b->cycles += p;
		} else if (idx == n - 1) {
			bool more = gsnGt(b);
			gsnBranch(b, more);
			if (!more) {
				return -1;
			}
			idx = 0;
			continue;
		} else if (idx == 0) {
			_synthLdm(b);
		} else if (loop == 0) {
			// square: 1 + 4k: cmp; addcc; subcs; adds r7
			int k = (idx - 1) >> 2;
			int x = gsSynthRegs[k];
			switch ((idx - 1) & 3) {
			case 0:
				gsnSubs(b, r[7], r[6]);
				break;
			case 1:
				if (!b->c) {
					r[x] += r[11] << 6;
				}
				break;
			case 2:
				if (b->c) {
					r[x] -= r[11] << 6;
				}
				break;
			default:
				_synthStep(b);
				++idx;
				continue;
			}
			b->cycles += p;
		} else if (loop == 1) {
			// 1 + 6k: adds r7; rsb r9; lsl r6; sub r9; adds r2; mlane
			int k = (idx - 1) / 6;
			int x = gsSynthRegs[k];
			switch ((idx - 1) % 6) {
			case 0:
				_synthStep(b);
				++idx;
				continue;
			case 1:
				r[9] = (r[7] >> 24) - r[12];
				break;
			case 2:
				r[6] = r[7] << 1;
				break;
			case 3:
				r[9] -= r[6] >> 27;
				break;
			case 4:
				r[2] = gsnAdds(b, r[9], _asr(r[2], 1));
				break;
			default:
				if (!b->z) {
					r[x] = gsnMla(b, r[11], r[2], r[x]);
					++idx;
					continue;
				}
				break;
			}
			b->cycles += p;
		} else {
			// triangle, 1 + 4k: adds r7; rsbpl r9; submi r9; mla
			int k = (idx - 1) >> 2;
			int x = gsSynthRegs[k];
			switch ((idx - 1) & 3) {
			case 0:
				_synthStep(b);
				++idx;
				continue;
			case 1:
				if (!b->n) {
					r[9] = _asr(r[7], 23) - r[6];
				}
				break;
			case 2:
				if (b->n) {
					r[9] = r[12] - (r[7] >> 23);
				}
				break;
			default:
				r[x] = gsnMla(b, r[11], r[9], r[x]);
				++idx;
				continue;
			}
			b->cycles += p;
		}
		++idx;
	}
	return idx;
}

// Called (arm.c) for an ARM pc in 0x03000CBC-0x03000DF0.
__attribute__((noinline)) bool gsTrySynthJump(struct ARMCore* cpu) {
	uint32_t pc = cpu->gprs[ARM_PC] - WORD_SIZE_ARM;
	int loop;
	uint32_t base;
	if (pc - GS_SYNTH_SQUARE < 20 * 4) {
		loop = 0;
		base = GS_SYNTH_SQUARE;
	} else if (pc - GS_SYNTH_RAMP < 28 * 4) {
		loop = 1;
		base = GS_SYNTH_RAMP;
	} else if (pc - GS_SYNTH_TRI < 20 * 4) {
		loop = 2;
		base = GS_SYNTH_TRI;
	} else {
		return false;
	}
	struct GBA* gba = (struct GBA*) cpu->master;
	if (!gsHleMixOutEnabled || !gsnUsable(cpu, gba) || !_sigAt(gba, GS_SYNTH_PC, GS_SIG(79, 0xAFBBE50Bu))) {
		return false;
	}
	uint32_t* r = (uint32_t*) cpu->gprs;
	if (!gsnRam(r[5]) || (r[5] & 3) || !gsnRam(r[5] + 15)) {
		return false;
	}
	struct GsNative b;
	gsnBegin(&b, cpu, gba);
	int32_t before = b.cycles;
	int n = loop == 1 ? 28 : 20;
	int idx = _synthSteps(&b, cpu, loop, (pc - base) >> 2);
	if (b.cycles == before) {
		return false;
	}
	gsnEnd(&b, cpu, idx < 0 ? base + n * 4 : base + idx * 4);
	++gsSynthSteps;
	return true;
}

/* The Lost Age's synthesized waves: its square loop does 8 samples a pass
 * (0x03000F20, ldm / stmia of r0-r3, r9, sl, ip, lr, subs r8, r8, #8); the
 * ramp (0x03000FD0) and triangle (0x0300104C) loops are GS1's word for word.
 * Run one instruction at a time like gsTrySynthJump, entered anywhere in a
 * loop (arm.c PC ranges), each loop's code checked.
 */
#define GS2_SYNTH_SQUARE 0x03000F20u
#define GS2_SYNTH_RAMP 0x03000FD0u
#define GS2_SYNTH_TRI 0x0300104Cu


static const uint8_t gs2SquareRegs[8] = { 0, 1, 2, 3, 9, 10, 12, 14 };
unsigned gs2SynthSteps = 0;

// The square loop from instruction idx (36 words); as _synthSteps.
static int _gs2SquareSteps(struct GsNative* b, struct ARMCore* cpu, int idx) {
	uint32_t* r = b->r;
	int32_t p = b->p;
	while (b->cycles < cpu->nextEvent) {
		if ((idx == 0 || idx == 33) && (!gsnRam(r[5]) || (r[5] & 3) || (r[5] >> BASE_OFFSET) != ((r[5] + 31) >> BASE_OFFSET))) {
			return idx;
		}
		if (idx == 0) {
			gsnLoadMask(b, r[5], 0x560F);
		} else if (idx == 33) {
			gsnStoreMask(b, r[5], 0x560F);
			r[5] += 32;
		} else if (idx == 34) {
			r[8] = gsnSubs(b, r[8], 8);
			b->cycles += p;
		} else if (idx == 35) {
			bool more = gsnGt(b);
			gsnBranch(b, more);
			if (!more) {
				return -1;
			}
			idx = 0;
			continue;
		} else {
			// 1 + 4k: cmp r7, r6; addcc X, X, fp, lsl #6; subcs X, X, fp, lsl #6; adds r7, r7, r4, lsl #3
			int x = gs2SquareRegs[(idx - 1) >> 2];
			switch ((idx - 1) & 3) {
			case 0:
				gsnSubs(b, r[7], r[6]);
				break;
			case 1:
				if (!b->c) {
					r[x] += r[11] << 6;
				}
				break;
			case 2:
				if (b->c) {
					r[x] -= r[11] << 6;
				}
				break;
			default:
				_synthStep(b);
				++idx;
				continue;
			}
			b->cycles += p;
		}
		++idx;
	}
	return idx;
}

// Called (arm.c) for an ARM pc in one of the three loops.
__attribute__((noinline)) bool gsTryGs2SynthJump(struct ARMCore* cpu) {
	uint32_t pc = cpu->gprs[ARM_PC] - WORD_SIZE_ARM;
	int loop;
	uint32_t base;
	int n;
	uint32_t sigN, sigH;
	if (pc - GS2_SYNTH_SQUARE < 36 * 4) {
		loop = 3;
		base = GS2_SYNTH_SQUARE;
		n = 36;
		sigN = 36;
		sigH = 0x635DA7E3u;
	} else if (pc - GS2_SYNTH_RAMP < 28 * 4) {
		loop = 1;
		base = GS2_SYNTH_RAMP;
		n = 28;
		sigN = 28;
		sigH = 0x3296C2E1u;
	} else if (pc - GS2_SYNTH_TRI < 20 * 4) {
		loop = 2;
		base = GS2_SYNTH_TRI;
		n = 20;
		sigN = 20;
		sigH = 0x1D83A912u;
	} else {
		return false;
	}
	struct GBA* gba = (struct GBA*) cpu->master;
	if (!gsHleMixOutEnabled || !gsnUsable(cpu, gba) || !_sigAt(gba, base, sigN, sigH)) {
		return false;
	}
	struct GsNative b;
	gsnBegin(&b, cpu, gba);
	int32_t before = b.cycles;
	int idx = (pc - base) >> 2;
	if (loop == 3) {
		idx = _gs2SquareSteps(&b, cpu, idx);
	} else {
		uint32_t* r = b.r;
		if (!gsnRam(r[5]) || (r[5] & 3) || !gsnRam(r[5] + 15)) {
			return false;
		}
		idx = _synthSteps(&b, cpu, loop, idx);
	}
	if (b.cycles == before) {
		return false;
	}
	gsnEnd(&b, cpu, idx < 0 ? base + n * 4 : base + idx * 4);
	++gs2SynthSteps;
	return true;
}

/* The resident library's fixed-point transforms against the current matrix
 * at 0x03000350 (the 3x3 in 16.16, row by row, then the translation), two
 * leaf routines of smull / smlal triples:
 *  - 0x03000250: [r1] = [r0] * M + T for the vector at r0, r1 += 12
 *  - 0x030002C0: M = A * M in place for the 3x3 + translation A at r0 (the
 *    rows go to a 36-byte stack buffer, then all 12 words are stored back)
 * Run one instruction at a time like _mixOutSteps (stopping exactly where
 * the interpreter would for an event), entered anywhere before the
 * returning bx (arm.c checks the PC range), which is the interpreter's, as
 * is any block load or store that isn't in RAM.
 */
#define GS_MATVEC_PC 0x03000250u
#define GS_MATVEC_RET 27 // bx lr
#define GS_MATMUL_PC 0x030002C0u
#define GS_MATMUL_LOOP 3 // add r1, pc, #124
#define GS_MATMUL_RET 35 // bx lr
#define GS_MAT_DATA 0x03000350u


unsigned gsMatSteps = 0;

// The three accumulators (r8:r9, sl:fp, ip:lr), low and high words.
static const int8_t gsMatLo[3] = { 8, 10, 12 };
static const int8_t gsMatHi[3] = { 9, 11, 14 };

static inline bool _matRam(uint32_t address, uint32_t size) {
	return gsnRam(address) && gsnRam(address + size - 1);
}

// The shared tails: lsr lo, lo, #16 / orr lo, lo, hi, lsl #16 (i = 0-5).
static inline void _matShift(struct GsNative* b, int i) {
	int lo = gsMatLo[i >> 1];
	if (i & 1) {
		b->r[lo] |= b->r[gsMatHi[i >> 1]] << 16;
	} else {
		b->r[lo] >>= 16;
	}
	b->cycles += b->p;
}

static int _matVecSteps(struct GsNative* b, struct ARMCore* cpu, int idx) {
	uint32_t* r = b->r;
	for (; idx < GS_MATVEC_RET; ++idx) {
		if (b->cycles >= cpu->nextEvent) {
			return idx;
		}
		switch (idx) {
		case 0: // push {r5-fp, lr}
			if (!_matRam(r[13] - 32, 32)) {
				return idx;
			}
			r[13] -= 32;
			gsnStoreMask(b, r[13], 0x4FE0);
			break;
		case 1: // ldm r0, {r2-r4}
			if (!_matRam(r[0], 12)) {
				return idx;
			}
			gsnLoadMask(b, r[0], 0x1C);
			break;
		case 2: // add r0, pc, #240
			r[0] = GS_MAT_DATA;
			b->cycles += b->p;
			break;
		case 3:
		case 7:
		case 11:
		case 21: // ldm r0!, {r5-r7}
			if (!_matRam(r[0], 12)) {
				return idx;
			}
			gsnLoadMask(b, r[0], 0xE0);
			r[0] += 12;
			break;
		case 4:
		case 5:
		case 6: // smull lo, hi, r2, r5+k
			gsnSmull(b, gsMatLo[idx - 4], gsMatHi[idx - 4], r[2], r[1 + idx]);
			break;
		case 8:
		case 9:
		case 10: // smlal lo, hi, r3, r5+k
			gsnSmlal(b, gsMatLo[idx - 8], gsMatHi[idx - 8], r[3], r[idx - 3]);
			break;
		case 12:
		case 13:
		case 14: // smlal lo, hi, r4, r5+k
			gsnSmlal(b, gsMatLo[idx - 12], gsMatHi[idx - 12], r[4], r[idx - 7]);
			break;
		case 22:
		case 23:
		case 24: // add r5+k, r5+k, lo
			r[idx - 17] += r[gsMatLo[idx - 22]];
			b->cycles += b->p;
			break;
		case 25: // stmia r1!, {r5-r7}
			if (!_matRam(r[1], 12)) {
				return idx;
			}
			gsnStoreMask(b, r[1], 0xE0);
			r[1] += 12;
			break;
		case 26: // pop {r5-fp, lr}
			if (!_matRam(r[13], 32)) {
				return idx;
			}
			gsnLoadMask(b, r[13], 0x4FE0);
			r[13] += 32;
			break;
		default: // 15-20
			_matShift(b, idx - 15);
			break;
		}
	}
	return idx;
}

static int _matMulSteps(struct GsNative* b, struct ARMCore* cpu, int idx) {
	uint32_t* r = b->r;
	while (idx < GS_MATMUL_RET) {
		if (b->cycles >= cpu->nextEvent) {
			return idx;
		}
		switch (idx) {
		case 0: // push {r5-fp, lr}
			if (!_matRam(r[13] - 32, 32)) {
				return idx;
			}
			r[13] -= 32;
			gsnStoreMask(b, r[13], 0x4FE0);
			break;
		case 1: // sub sp, sp, #36
			r[13] -= 36;
			b->cycles += b->p;
			break;
		case 2: // mov r4, sp
			r[4] = r[13];
			b->cycles += b->p;
			break;
		case 3: // add r1, pc, #124
			r[1] = GS_MAT_DATA;
			b->cycles += b->p;
			break;
		case 4: // ldm r0!, {r2, r3}
			if (!_matRam(r[0], 8)) {
				return idx;
			}
			gsnLoadMask(b, r[0], 0xC);
			r[0] += 8;
			break;
		case 5:
		case 9:
		case 13:
		case 28: // ldm r1!, {r5-r7}
			if (!_matRam(r[1], 12)) {
				return idx;
			}
			gsnLoadMask(b, r[1], 0xE0);
			r[1] += 12;
			break;
		case 6:
		case 7:
		case 8: // smull lo, hi, r5+k, r2
			gsnSmull(b, gsMatLo[idx - 6], gsMatHi[idx - 6], r[idx - 1], r[2]);
			break;
		case 10:
		case 11:
		case 12: // smlal lo, hi, r5+k, r3
			gsnSmlal(b, gsMatLo[idx - 10], gsMatHi[idx - 10], r[idx - 5], r[3]);
			break;
		case 14: // ldr r2, [r0], #4
			if (!_matRam(r[0], 4)) {
				return idx;
			}
			r[2] = gsnLoad32(b, r[0]);
			r[0] += 4;
			break;
		case 15:
		case 16:
		case 17: // smlal lo, hi, r5+k, r2
			gsnSmlal(b, gsMatLo[idx - 15], gsMatHi[idx - 15], r[idx - 10], r[2]);
			break;
		case 24: // sub r2, r4, sp
			r[2] = r[4] - r[13];
			b->cycles += b->p;
			break;
		case 25: // cmp r2, #36
			gsnSubs(b, r[2], 36);
			b->cycles += b->p;
			break;
		case 26: // stmiane r4!, {r8, sl, ip}
			if (b->z) {
				b->cycles += b->p;
				break;
			}
			if (!_matRam(r[4], 12)) {
				return idx;
			}
			gsnStoreMask(b, r[4], 0x1500);
			r[4] += 12;
			break;
		case 27: // bne the next row
			gsnBranch(b, !b->z);
			if (!b->z) {
				idx = GS_MATMUL_LOOP;
				continue;
			}
			break;
		case 29: // add ip, ip, r7
			r[12] += r[7];
			b->cycles += b->p;
			break;
		case 30: // add fp, sl, r6
			r[11] = r[10] + r[6];
			b->cycles += b->p;
			break;
		case 31: // add sl, r8, r5
			r[10] = r[8] + r[5];
			b->cycles += b->p;
			break;
		case 32: // pop {r0, r2-r9}
			if (!_matRam(r[13], 36)) {
				return idx;
			}
			gsnLoadMask(b, r[13], 0x3FD);
			r[13] += 36;
			break;
		case 33: // stmdb r1, {r0, r2-ip}
			if (!_matRam(r[1] - 48, 48)) {
				return idx;
			}
			gsnStoreMask(b, r[1] - 48, 0x1FFD);
			break;
		case 34: // pop {r5-fp, lr}
			if (!_matRam(r[13], 32)) {
				return idx;
			}
			gsnLoadMask(b, r[13], 0x4FE0);
			r[13] += 32;
			break;
		default: // 18-23
			_matShift(b, idx - 18);
			break;
		}
		++idx;
	}
	return idx;
}

// Called (arm.c) anywhere in 0x03000250-0x0300034F.
__attribute__((noinline)) bool gsTryMatJump(struct ARMCore* cpu) {
	uint32_t pc = cpu->gprs[ARM_PC] - WORD_SIZE_ARM;
	struct GBA* gba = (struct GBA*) cpu->master;
	bool vec = pc < GS_MATMUL_PC;
	uint32_t base = vec ? GS_MATVEC_PC : GS_MATMUL_PC;
	int ret = vec ? GS_MATVEC_RET : GS_MATMUL_RET;
	int idx = (pc - base) >> 2;
	if (pc - GS_MATVEC_PC >= 0x100 || idx >= ret || !gsHleMixOutEnabled || !gsnUsable(cpu, gba) ||
	    !(vec ? _sigAt(gba, base, GS_SIG(28, 0x1A63D16Bu)) : _sigAt(gba, base, GS_SIG(36, 0xB74BBC11u)))) {
		return false;
	}
	struct GsNative b;
	gsnBegin(&b, cpu, gba);
	int32_t before = b.cycles;
	idx = vec ? _matVecSteps(&b, cpu, idx) : _matMulSteps(&b, cpu, idx);
	if (b.cycles == before) {
		return false;
	}
	gsnEnd(&b, cpu, base + idx * 4);
	++gsMatSteps;
	return true;
}

/* The sprite list build at 0x0300247C (IWRAM overlay, once a frame): scans
 * the 256 bucket heads below 0x03001800 four at a time from the top
 *   L: ldmdb r2!, {r3-r6}; 4x (movs r6, rX; blne W); subs ip, ip, #1; bne L
 * and for each non-empty bucket walks its list of {next, attr01, attr2}
 * nodes into the OAM buffer at r0, at most r1 (128) entries:
 *   W: 2x (ldm r6, {r6-r8}; stmia r0!, {r7, r8}; subs r1, r1, #1;
 *          beq 0x03002508; cmp r6, #0; bxeq lr); b W
 * Most buckets are empty, so it was ~5% of everything still interpreted in
 * the replay. Run one instruction at a time like _mixOutSteps from
 * anywhere in 0x03002490-0x03002504 (arm.c checks the PC range); the
 * routine's prologue, the fill after the scan and the exit at 0x03002508
 * are the interpreter's, as is any load or store outside RAM. The battle
 * overlay has the same code at 0x03004300 (~2.3M instructions in the
 * recorded battle); only the scan and the walk are checked there.
 */
#define GS_OAMSCAN_PC 0x03002490u
#define GS_OAMSCAN_PC2 0x03004300u
#define GS_OAMSCAN_DONE 11 // 0x030024BC, the fill after the scan
#define GS_OAMSCAN_WALK 17 // 0x030024D4
#define GS_OAMSCAN_FULL 30 // 0x03002508, entries used up
#define GS_OAMSCAN_END 30

// A lossy 16-bit hint per instruction (gs_sig.h), for the quick opcode check.
static const uint16_t gsOamScanCodeHint[] = {
	0x0793, 0xBD9F, 0xB3D1, 0x1F67, 0x7762, 0x8130, 0x3AF3, 0xE2F8, 0xFE84, 0x3718, 0x4066, 0x9A71,
	0x9E1F, 0x08A9, 0xE418, 0xE99E, 0x870B, 0x96CA, 0xC9D6, 0xD8D3, 0xDBBB, 0xD476, 0xD536, 0x96CA,
	0xC9D6, 0xD8D3, 0x266E, 0xD476, 0xD536, 0xD3F7,
};

unsigned gsOamScanSteps = 0;

static int _oamScanSteps(struct GsNative* b, struct ARMCore* cpu, uint32_t base, int idx) {
	uint32_t* r = b->r;
	while (idx < GS_OAMSCAN_END) {
		if (b->cycles >= cpu->nextEvent) {
			return idx;
		}
		if (idx > GS_OAMSCAN_WALK) {
			// The walk's second copy, as its first.
			int w = idx - GS_OAMSCAN_WALK;
			if (w >= 6) {
				if (w == 12) {
					// b W
					gsnBranch(b, true);
					idx = GS_OAMSCAN_WALK;
					continue;
				}
				w -= 6;
			}
			switch (w) {
			case 1: // stmia r0!, {r7, r8}
				if (!gsnRam(r[0]) || !gsnRam(r[0] + 7)) {
					return idx;
				}
				gsnStoreMask(b, r[0], 0x180);
				r[0] += 8;
				break;
			case 2: // subs r1, r1, #1
				r[1] = gsnSubs(b, r[1], 1);
				b->cycles += b->p;
				break;
			case 3: // beq 0x03002508
				gsnBranch(b, b->z);
				if (b->z) {
					return GS_OAMSCAN_FULL;
				}
				break;
			case 4: // cmp r6, #0
				gsnSubs(b, r[6], 0);
				b->cycles += b->p;
				break;
			case 5: // bxeq lr, back into the scan
				if (b->z) {
					uint32_t back = r[14] - base;
					if (back > 9 * 4 || (back & 3)) {
						return idx;
					}
					gsnBranch(b, true);
					idx = back >> 2;
					continue;
				}
				b->cycles += b->p;
				break;
			default: // 0: ldm r6, {r6-r8}
				if (!gsnRam(r[6]) || !gsnRam(r[6] + 11)) {
					return idx;
				}
				gsnLoadMask(b, r[6], 0x1C0);
				break;
			}
			++idx;
			continue;
		}
		switch (idx) {
		case 0: // ldmdb r2!, {r3-r6}
			if (!gsnRam(r[2] - 16) || !gsnRam(r[2] - 1)) {
				return idx;
			}
			r[2] -= 16;
			gsnLoadMask(b, r[2], 0x78);
			break;
		case 1:
		case 3:
		case 5:
		case 7: // movs r6, rX (r6, r5, r4, r3)
			r[6] = r[6 - (idx >> 1)];
			b->n = r[6] >> 31;
			b->z = !r[6];
			b->cycles += b->p;
			break;
		case 2:
		case 4:
		case 6:
		case 8: // blne W
			gsnBranch(b, !b->z);
			if (!b->z) {
				r[14] = base + (idx + 1) * 4;
				idx = GS_OAMSCAN_WALK;
				continue;
			}
			break;
		case 9: // subs ip, ip, #1
			r[12] = gsnSubs(b, r[12], 1);
			b->cycles += b->p;
			break;
		case 10: // bne L
			gsnBranch(b, !b->z);
			if (!b->z) {
				idx = 0;
				continue;
			}
			return GS_OAMSCAN_DONE;
		case GS_OAMSCAN_WALK: // ldm r6, {r6-r8}
			if (!gsnRam(r[6]) || !gsnRam(r[6] + 11)) {
				return idx;
			}
			gsnLoadMask(b, r[6], 0x1C0);
			break;
		default: // 11-16, the fill's setup
			return idx;
		}
		++idx;
	}
	return idx;
}

// Called (arm.c) anywhere in 0x03002490-0x03002507 or 0x03004300-0x03004377.
__attribute__((noinline)) bool gsTryOamScanJump(struct ARMCore* cpu) {
	uint32_t pc = cpu->gprs[ARM_PC] - WORD_SIZE_ARM;
	struct GBA* gba = (struct GBA*) cpu->master;
	uint32_t base = pc - GS_OAMSCAN_PC < GS_OAMSCAN_END * 4 ? GS_OAMSCAN_PC : GS_OAMSCAN_PC2;
	int idx = (pc - base) >> 2;
	// Another overlay at these addresses fails on the opcode, not the whole check.
	if (pc - base >= GS_OAMSCAN_END * 4 || (idx >= GS_OAMSCAN_DONE && idx < GS_OAMSCAN_WALK) ||
	    gsHint16(cpu->prefetch[0]) != gsOamScanCodeHint[idx] || !gsHleMixOutEnabled || !gsnUsable(cpu, gba)) {
		return false;
	}
	if (base == GS_OAMSCAN_PC ? !_sigAt(gba, base, GS_SIG(30, 0x72954691u))
	                          : !_sigAt(gba, base, GS_SIG(11, 0x4C54383Au)) ||
	                                !_sigAt(gba, base + GS_OAMSCAN_WALK * 4, GS_SIG(13, 0x7F56845Du))) {
		return false;
	}
	struct GsNative b;
	gsnBegin(&b, cpu, gba);
	int32_t before = b.cycles;
	idx = _oamScanSteps(&b, cpu, base, idx);
	if (b.cycles == before) {
		return false;
	}
	gsnEnd(&b, cpu, base + idx * 4);
	++gsOamScanSteps;
	return true;
}

/* The resident library's word fill at 0x03000180 (r0 = destination, r1 =
 * bytes, r2-r9 the value): a computed jump into eight stmia r0!, {r2-r9},
 * then 256 bytes a pass:
 *   L: 8x stmia r0!, {r2-r9}; subs r1, r1, #0x100; bpl L
 * (~1.4M instructions in the recorded battle, more in the replay). One
 * instruction at a time like _oamScanSteps from anywhere in 0x03000194-
 * 0x030001BB (arm.c checks the PC range); aligned RAM destinations (not
 * over the routine itself) or BG VRAM; the tail at 0x030001BC is the
 * interpreter's.
 */
#define GS_WORDFILL_PC 0x03000194u
#define GS_WORDFILL_END 10

// A lossy 16-bit hint per instruction (gs_sig.h), for the quick opcode check.
static const uint16_t gsWordFillCodeHint[] = {
	0xDBA8, 0xDBA8, 0xDBA8, 0xDBA8, 0xDBA8, 0xDBA8, 0xDBA8, 0xDBA8, 0x7287, 0x1E9D,
};

unsigned gsWordFillSteps = 0;
unsigned gsWordFillMiss = 0;
uint32_t gsWordFillMissAt = 0;

static int32_t _vramStoreCost(struct GsNative* b, struct ARMCore* cpu, struct GBA* gba, int32_t start, int count);
static void _vramStore(struct GsNative* b, struct GBA* gba, uint32_t address, int first, int count, int32_t cost);

static int _wordFillSteps(struct GsNative* b, struct ARMCore* cpu, struct GBA* gba, int idx) {
	uint32_t* r = b->r;
	while (idx < GS_WORDFILL_END) {
		if (b->cycles >= cpu->nextEvent) {
			return idx;
		}
		if (idx < 8) {
			// stmia r0!, {r2-r9}: RAM, or BG VRAM (STORE_VRAM with its PPU stall)
			uint32_t to = r[0];
			if (!(to & 3) && gsnRam(to) && gsnRam(to + 31) &&
			    !(gsnIwram(to) && (to & (GBA_SIZE_IWRAM - 1)) - 0x160u < 0x60u)) {
				gsnStoreMask(b, to, 0x3FC);
			} else if (!(to & 3) && (to >> BASE_OFFSET) == GBA_REGION_VRAM && (to & 0x0001FFFF) + 31 < 0x00010000) {
				_vramStore(b, gba, to, 2, 8, _vramStoreCost(b, cpu, gba, b->cycles, 8));
			} else {
				++gsWordFillMiss;
				gsWordFillMissAt = to;
				return idx;
			}
			r[0] = to + 32;
		} else if (idx == 8) {
			// subs r1, r1, #0x100
			r[1] = gsnSubs(b, r[1], 0x100);
			b->cycles += b->p;
		} else {
			// bpl L
			gsnBranch(b, !b->n);
			if (!b->n) {
				idx = 0;
				continue;
			}
		}
		++idx;
	}
	return idx;
}

// Called (arm.c) anywhere in 0x03000194-0x030001BB.
__attribute__((noinline)) bool gsTryWordFillJump(struct ARMCore* cpu) {
	uint32_t pc = cpu->gprs[ARM_PC] - WORD_SIZE_ARM;
	struct GBA* gba = (struct GBA*) cpu->master;
	int idx = (pc - GS_WORDFILL_PC) >> 2;
	if (pc - GS_WORDFILL_PC >= GS_WORDFILL_END * 4 || gsHint16(cpu->prefetch[0]) != gsWordFillCodeHint[idx] || !gsHleMixOutEnabled ||
	    !gsnUsable(cpu, gba) || !_sigAt(gba, GS_WORDFILL_PC, GS_SIG(10, 0xFF7048AAu))) {
		return false;
	}
	struct GsNative b;
	gsnBegin(&b, cpu, gba);
	int32_t before = b.cycles;
	idx = _wordFillSteps(&b, cpu, gba, idx);
	if (b.cycles == before) {
		return false;
	}
	gsnEnd(&b, cpu, GS_WORDFILL_PC + idx * 4);
	++gsWordFillSteps;
	return true;
}

/* The resident library's byte decoder at 0x030005C0 (r0 = data, its first
 * halfword the offset of the flag stream r2; r1 = destination): flag bits
 * from the low end, 1 = a literal from r0, 0 = a copy of (n >> 12) + 1
 * bytes (16 + one more byte when that is 0) from r6 - (n & 0xFFF), r6 the
 * data start; n = 0 ends. Bytes above 0xDF skip that many minus 0xDF
 * destination bytes instead (transparent runs):
 *   0x030005E0: ldrb r3, [r2], #1; orr r3, r3, #0x100
 *   0x030005E8: lsrs r3, r3, #1; bcc copy; beq 0x030005E0
 *               ldrb r4, [r0], #1; subs r5, r4, #0xDF; addhi r1, r1, r5;
 *               strbls r4, [r1], #1; b 0x030005E8
 *   copy:       ldrb r4, [r2], #1; ldrb ip, [r2], #1; orrs r4, ip, r4, lsl #8;
 *               beq 0x0300064C; bic ip, r4, #0xF000; sub ip, r6, ip;
 *               lsrs r4, r4, #12; ldrbeq r4, [r2], #1; addeq r4, r4, #16;
 *               add r4, r4, #1
 *   0x03000630: ldrb r5, [ip], #1; subs r7, r5, #0xDF; addhi r1, r1, r7;
 *               strbls r5, [r1], #1; subs r4, r4, #1; bpl 0x03000630;
 *               b 0x030005E8
 * Run one instruction at a time like _mixOutSteps from anywhere in
 * 0x030005E0-0x03000648 (arm.c checks the PC range); the end at 0x0300064C
 * is the interpreter's, as is a load from outside RAM / ROM or a store
 * outside RAM.
 */
#define GS_LZ_PC 0x030005E0u
#define GS_LZ_END 27 // 0x0300064C: pop {r5-r7}; mov r0, #0; bx lr


unsigned gsLzSteps = 0;

// ldrb rd, [rn], #1 from RAM or ROM; false (nothing done) for anything else.
static inline bool _lzLoad(struct GsNative* b, int rd, int rn) {
	uint32_t address = b->r[rn];
	if (!gsnReadable8(b, address)) {
		return false;
	}
	b->r[rd] = gsnLoad8Any(b, address);
	b->r[rn] = address + 1;
	return true;
}

// strbls rd, [r1], #1 after subs (addhi r1, r1, skip otherwise, one step
// earlier): false (nothing done) for a store outside RAM.
static inline bool _lzStoreLs(struct GsNative* b, int rd) {
	if (b->c && !b->z) {
		b->cycles += b->p;
		return true;
	}
	if (!gsnRam(b->r[1])) {
		return false;
	}
	gsnStore8(b, b->r[1], b->r[rd]);
	b->r[1] += 1;
	return true;
}

static int _lzSteps(struct GsNative* b, struct ARMCore* cpu, int idx) {
	uint32_t* r = b->r;
	while (idx < GS_LZ_END) {
		if (b->cycles >= cpu->nextEvent) {
			return idx;
		}
		switch (idx) {
		case 0: // ldrb r3, [r2], #1
			if (!_lzLoad(b, 3, 2)) {
				return idx;
			}
			break;
		case 1: // orr r3, r3, #0x100
			r[3] |= 0x100;
			b->cycles += b->p;
			break;
		case 2: // lsrs r3, r3, #1
			b->c = r[3] & 1;
			r[3] >>= 1;
			b->n = 0;
			b->z = !r[3];
			b->cycles += b->p;
			break;
		case 3: // bcc copy
			gsnBranch(b, !b->c);
			if (!b->c) {
				idx = 10;
				continue;
			}
			break;
		case 4: // beq 0x030005E0
			gsnBranch(b, b->z);
			if (b->z) {
				idx = 0;
				continue;
			}
			break;
		case 5: // ldrb r4, [r0], #1
			if (!_lzLoad(b, 4, 0)) {
				return idx;
			}
			break;
		case 6: // subs r5, r4, #0xDF
			r[5] = gsnSubs(b, r[4], 0xDF);
			b->cycles += b->p;
			break;
		case 7: // addhi r1, r1, r5
			if (b->c && !b->z) {
				r[1] += r[5];
			}
			b->cycles += b->p;
			break;
		case 8: // strbls r4, [r1], #1
			if (!_lzStoreLs(b, 4)) {
				return idx;
			}
			break;
		case 9:
		case 26: // b 0x030005E8
			gsnBranch(b, true);
			idx = 2;
			continue;
		case 10: // ldrb r4, [r2], #1
			if (!_lzLoad(b, 4, 2)) {
				return idx;
			}
			break;
		case 11: // ldrb ip, [r2], #1
			if (!_lzLoad(b, 12, 2)) {
				return idx;
			}
			break;
		case 12: // orrs r4, ip, r4, lsl #8 (the shifter's carry: bit 24 of r4)
			b->c = (r[4] >> 24) & 1;
			r[4] = r[12] | (r[4] << 8);
			b->n = r[4] >> 31;
			b->z = !r[4];
			b->cycles += b->p;
			break;
		case 13: // beq 0x0300064C
			gsnBranch(b, b->z);
			if (b->z) {
				return GS_LZ_END;
			}
			break;
		case 14: // bic ip, r4, #0xF000
			r[12] = r[4] & ~0xF000u;
			b->cycles += b->p;
			break;
		case 15: // sub ip, r6, ip
			r[12] = r[6] - r[12];
			b->cycles += b->p;
			break;
		case 16: // lsrs r4, r4, #12
			b->c = (r[4] >> 11) & 1;
			r[4] >>= 12;
			b->n = 0;
			b->z = !r[4];
			b->cycles += b->p;
			break;
		case 17: // ldrbeq r4, [r2], #1
			if (!b->z) {
				b->cycles += b->p;
			} else if (!_lzLoad(b, 4, 2)) {
				return idx;
			}
			break;
		case 18: // addeq r4, r4, #16
			if (b->z) {
				r[4] += 16;
			}
			b->cycles += b->p;
			break;
		case 19: // add r4, r4, #1
			r[4] += 1;
			b->cycles += b->p;
			break;
		case 20: // ldrb r5, [ip], #1
			if (!_lzLoad(b, 5, 12)) {
				return idx;
			}
			break;
		case 21: // subs r7, r5, #0xDF
			r[7] = gsnSubs(b, r[5], 0xDF);
			b->cycles += b->p;
			break;
		case 22: // addhi r1, r1, r7
			if (b->c && !b->z) {
				r[1] += r[7];
			}
			b->cycles += b->p;
			break;
		case 23: // strbls r5, [r1], #1
			if (!_lzStoreLs(b, 5)) {
				return idx;
			}
			break;
		case 24: // subs r4, r4, #1
			r[4] = gsnSubs(b, r[4], 1);
			b->cycles += b->p;
			break;
		case 25: // bpl 0x03000630
			gsnBranch(b, !b->n);
			if (!b->n) {
				idx = 20;
				continue;
			}
			break;
		}
		++idx;
	}
	return idx;
}

// Called (arm.c) anywhere in 0x030005E0-0x03000648.
__attribute__((noinline)) bool gsTryLzJump(struct ARMCore* cpu) {
	uint32_t pc = cpu->gprs[ARM_PC] - WORD_SIZE_ARM;
	struct GBA* gba = (struct GBA*) cpu->master;
	if (pc - GS_LZ_PC >= GS_LZ_END * 4 || !gsHleMixOutEnabled || !gsnUsable(cpu, gba) ||
	    !_sigAt(gba, GS_LZ_PC, GS_SIG(27, 0xD74D3394u))) {
		return false;
	}
	struct GsNative b;
	gsnBegin(&b, cpu, gba);
	int32_t before = b.cycles;
	int idx = _lzSteps(&b, cpu, (pc - GS_LZ_PC) >> 2);
	if (b.cycles == before) {
		return false;
	}
	gsnEnd(&b, cpu, GS_LZ_PC + idx * 4);
	++gsLzSteps;
	return true;
}

/* A tile copy in the 0x03002000 overlay: r2 rows x r1 bytes of an 8bpp
 * bitmap at r0 (stride r1) into 8x8 tiles at r3, 64 bytes a tile:
 *   0x03002010: mov ip, r1
 *   0x03002014: 2x (4x (ldm r0, {2 regs}; add r0, r0, r1) with the last
 *               ldm r0!; stmia r3!, {r4-fp}); subs ip, ip, #8;
 *               subgt r0, r0, r1, lsl #3; bgt 0x03002014
 *               sub r0, r0, r1; subs r2, r2, #8; bgt 0x03002010
 * Run one instruction at a time like _mixOutSteps from anywhere in
 * 0x03002010-0x03002070 (arm.c checks the PC range); the pop at 0x03002074
 * is the interpreter's, as is a block load or store outside RAM.
 */
#define GS_TILECOPY_PC 0x03002010u
#define GS_TILECOPY_END 25 // 0x03002074: pop {r5-fp}; bx lr

// A lossy 16-bit hint per instruction (gs_sig.h), for the quick opcode check.
static const uint16_t gsTileCopyCodeHint[] = {
	0xD91C, 0x85F6, 0x56B7, 0x852B, 0x56B7, 0x81FD, 0x56B7, 0x7544, 0x56B7, 0x77D6, 0x85F6, 0x56B7,
	0x852B, 0x56B7, 0x81FD, 0x56B7, 0xAB64, 0x56B7, 0x77D6, 0x8A9C, 0x1DAE, 0xC23B, 0xEA77, 0x1DA3,
	0x495D,
};

unsigned gsTileCopySteps = 0;
unsigned gsTileCopyStops = 0; // stmia outside RAM

static int _tileCopySteps(struct GsNative* b, struct ARMCore* cpu, int idx) {
	uint32_t* r = b->r;
	while (idx < GS_TILECOPY_END) {
		if (b->cycles >= cpu->nextEvent) {
			return idx;
		}
		switch (idx) {
		case 0: // mov ip, r1
			r[12] = r[1];
			b->cycles += b->p;
			break;
		case 1:
		case 3:
		case 5:
		case 7:
		case 10:
		case 12:
		case 14:
		case 16: { // ldm r0, {r4 + 2k, r5 + 2k} (ldm r0! at 16)
			int k = (idx < 9 ? idx - 1 : idx - 10) >> 1;
			if (!gsnRam(r[0]) || !gsnRam(r[0] + 7)) {
				return idx;
			}
			gsnLoadMask(b, r[0], 0x30u << (2 * k));
			if (idx == 16) {
				r[0] += 8;
			}
			break;
		}
		case 9:
		case 18: // stmia r3!, {r4-fp}
			if (!gsnRam(r[3]) || !gsnRam(r[3] + 31)) {
				++gsTileCopyStops;
				return idx;
			}
			gsnStoreMask(b, r[3], 0xFF0);
			r[3] += 32;
			break;
		case 19: // subs ip, ip, #8
			r[12] = gsnSubs(b, r[12], 8);
			b->cycles += b->p;
			break;
		case 20: // subgt r0, r0, r1, lsl #3
			if (gsnGt(b)) {
				r[0] -= r[1] << 3;
			}
			b->cycles += b->p;
			break;
		case 21: // bgt 0x03002014
			gsnBranch(b, gsnGt(b));
			if (gsnGt(b)) {
				idx = 1;
				continue;
			}
			break;
		case 22: // sub r0, r0, r1
			r[0] -= r[1];
			b->cycles += b->p;
			break;
		case 23: // subs r2, r2, #8
			r[2] = gsnSubs(b, r[2], 8);
			b->cycles += b->p;
			break;
		case 24: // bgt 0x03002010
			gsnBranch(b, gsnGt(b));
			if (gsnGt(b)) {
				idx = 0;
				continue;
			}
			break;
		default: // add r0, r0, r1
			r[0] += r[1];
			b->cycles += b->p;
			break;
		}
		++idx;
	}
	return idx;
}

// Called (arm.c) anywhere in 0x03002010-0x03002070.
__attribute__((noinline)) bool gsTryTileCopyJump(struct ARMCore* cpu) {
	uint32_t pc = cpu->gprs[ARM_PC] - WORD_SIZE_ARM;
	struct GBA* gba = (struct GBA*) cpu->master;
	// Another overlay at these addresses fails on the opcode, not the whole check.
	if (pc - GS_TILECOPY_PC >= GS_TILECOPY_END * 4 || gsHint16(cpu->prefetch[0]) != gsTileCopyCodeHint[(pc - GS_TILECOPY_PC) >> 2] ||
	    !gsHleMixOutEnabled || !gsnUsable(cpu, gba) ||
	    !_sigAt(gba, GS_TILECOPY_PC, GS_SIG(25, 0x6C25CAA9u))) {
		return false;
	}
	struct GsNative b;
	gsnBegin(&b, cpu, gba);
	int32_t before = b.cycles;
	int idx = _tileCopySteps(&b, cpu, (pc - GS_TILECOPY_PC) >> 2);
	if (b.cycles == before) {
		return false;
	}
	gsnEnd(&b, cpu, GS_TILECOPY_PC + idx * 4);
	++gsTileCopySteps;
	return true;
}

/* The library's 16.16 multiply at 0x03000118, called from Thumb with the
 * return in ip (~1.7M calls in the replay):
 *   smull r2, r0, r1, r0; lsl r0, r0, #16; orr r0, r0, r2, lsr #16;
 *   add ip, ip, #1; bx ip
 * The four before the bx, one at a time (stopping for an event like the
 * others); the bx back to Thumb is the interpreter's.
 */
#define GS_MUL16_PC 0x03000118u
#define GS_MUL16_RET 4


unsigned gsMul16Calls = 0;

// Called (arm.c) anywhere in 0x03000118-0x03000124.
__attribute__((noinline)) bool gsTryMul16Jump(struct ARMCore* cpu) {
	uint32_t pc = cpu->gprs[ARM_PC] - WORD_SIZE_ARM;
	struct GBA* gba = (struct GBA*) cpu->master;
	int idx = (pc - GS_MUL16_PC) >> 2;
	if (pc - GS_MUL16_PC >= GS_MUL16_RET * 4 || !gsHleMixOutEnabled || !gsnUsable(cpu, gba) ||
	    !_sigAt(gba, GS_MUL16_PC, GS_SIG(5, 0x368B314Fu))) {
		return false;
	}
	struct GsNative b;
	gsnBegin(&b, cpu, gba);
	uint32_t* r = b.r;
	for (; idx < GS_MUL16_RET && b.cycles < cpu->nextEvent; ++idx) {
		switch (idx) {
		case 0: // smull r2, r0, r1, r0
			gsnSmull(&b, 2, 0, r[1], r[0]);
			break;
		case 1: // lsl r0, r0, #16
			r[0] <<= 16;
			b.cycles += b.p;
			break;
		case 2: // orr r0, r0, r2, lsr #16
			r[0] |= r[2] >> 16;
			b.cycles += b.p;
			break;
		default: // add ip, ip, #1
			r[12] += 1;
			b.cycles += b.p;
			break;
		}
	}
	gsnEnd(&b, cpu, GS_MUL16_PC + idx * 4);
	++gsMul16Calls;
	return true;
}

/* Battle palette brightening, a routine the game copies onto the stack
 * (seen at 0x03007BCC; the address follows the stack, so it is found by
 * its code): 4 words (8 colors) a pass, kept at r2 and brightened in place
 * with per-byte clamping (r1 = 0x01010101, ip the step):
 *   L: ldm r0, {r4-r7}; stmia r2!, {r4-r7}
 *      4x (add r8, X, ip; and r3, r1, r8, lsr #7; rsb r3, r3, r3, lsl #7;
 *          and X, r8, r3)
 *      stmia r0!, {r4-r7}; cmp r0, lr; bne L
 * ~145K passes in a mini-boss battle, most of its action-phase frames.
 * Whole passes from the loop head (arm.c: its two opcodes) while they end
 * by the next event; RAM only.
 */
#define GS_PALADD_WORDS 21

unsigned gsPalAddPasses = 0;
unsigned gsPalAddStops = 0; // a block outside RAM / palette RAM
uint32_t gsPalAddStopR0, gsPalAddStopR2;
unsigned gsPalAddMiss = 0; // the opcodes but not the code

// ldm / stm of n words at `address` in RAM or palette RAM: GBALoadMultiple /
// GBAStoreMultiple's cost (one sequential wait more per word, the region's
// S-N first, one more cycle for a load).
static inline int32_t _blockCost(struct GsNative* b, uint32_t address, int n, bool load) {
	int region = address >> BASE_OFFSET;
	int32_t per = 1 + b->mem->waitstatesSeq32[region];
	return b->p + b->ns + b->mem->waitstatesSeq32[region] - b->mem->waitstatesNonseq32[region] + (load ? 1 : 0) + n * per;
}

static inline bool _palBlockOk(uint32_t address) {
	uint32_t end = address + 15;
	return (gsnRam(address) && gsnRam(end)) ||
	       ((address >> BASE_OFFSET) == GBA_REGION_PALETTE_RAM && (end >> BASE_OFFSET) == GBA_REGION_PALETTE_RAM);
}

// ldm X, {r4-r7} / stm X, {r4-r7}, RAM through gs_native.h, palette RAM as
// LOAD_PALETTE_RAM / STORE_PALETTE_RAM (the renderer told about changed
// words, high half first).
static void _palLoad4(struct GsNative* b, struct GBA* gba, uint32_t address) {
	if (gsnRam(address)) {
		gsnLoadMask(b, address, 0xF0);
		return;
	}
	b->cycles += _blockCost(b, address, 4, true);
	int i;
	for (i = 0; i < 4; ++i) {
		LOAD_32(b->r[4 + i], (address + i * 4) & (GBA_SIZE_PALETTE_RAM - 4), gba->video.palette);
	}
}

static void _palStore4(struct GsNative* b, struct GBA* gba, uint32_t address) {
	if (gsnRam(address)) {
		gsnStoreMask(b, address, 0xF0);
		return;
	}
	b->cycles += _blockCost(b, address, 4, false);
	int i;
	for (i = 0; i < 4; ++i) {
		uint32_t a = (address + i * 4) & (GBA_SIZE_PALETTE_RAM - 4);
		uint32_t value = b->r[4 + i], old;
		LOAD_32(old, a, gba->video.palette);
		if (old != value) {
			STORE_32(value, a, gba->video.palette);
			gba->video.renderer->writePalette(gba->video.renderer, a + 2, value >> 16);
			gba->video.renderer->writePalette(gba->video.renderer, a, value);
		}
	}
}

// The copy's stmia may go to BG VRAM (seen at 0x06007FF0): STORE_VRAM's
// cost, its PPU stall included (memory.c, from the video event's timing
// with cpu->cycles where the stmia starts, as the interpreter has it), so
// it can be known before storing anything.
extern int32_t gsMemoryStallVRAM(struct GBA* gba, int32_t wait, int extra);

static inline bool _bgVram16(uint32_t address) {
	return (address >> BASE_OFFSET) == GBA_REGION_VRAM && (address & 0x0001FFFF) + 15 < 0x00010000;
}

static int32_t _vramStoreCost(struct GsNative* b, struct ARMCore* cpu, struct GBA* gba, int32_t start, int count) {
	int32_t saved = cpu->cycles;
	cpu->cycles = start;
	int32_t wait = b->mem->waitstatesSeq32[GBA_REGION_VRAM] - b->mem->waitstatesNonseq32[GBA_REGION_VRAM];
	int i;
	for (i = 0; i < count; ++i) {
		++wait;
		if (gba->video.stallMask) {
			wait += gsMemoryStallVRAM(gba, wait, 1);
		}
		++wait;
	}
	cpu->cycles = saved;
	return b->p + b->ns + wait;
}

static void _vramStore(struct GsNative* b, struct GBA* gba, uint32_t address, int first, int count, int32_t cost) {
	int i;
	for (i = 0; i < count; ++i) {
		uint32_t a = (address + i * 4) & 0x0001FFFC;
		uint32_t value = b->r[first + i], old;
		LOAD_32(old, a, gba->video.vram);
		if (old != value) {
			STORE_32(value, a, gba->video.vram);
			gba->video.renderer->writeVRAM(gba->video.renderer, a + 2);
			gba->video.renderer->writeVRAM(gba->video.renderer, a);
		}
	}
	b->cycles += cost;
}

__attribute__((noinline)) bool gsTryPalAddJump(struct ARMCore* cpu) {
	uint32_t pc = cpu->gprs[ARM_PC] - WORD_SIZE_ARM;
	struct GBA* gba = (struct GBA*) cpu->master;
	if (!gsHleMixOutEnabled || !gsnUsable(cpu, gba) || !gsnIwram(pc)) {
		return false;
	}
	if (!_sigAt(gba, pc, GS_SIG(21, 0xB1F70E6Au))) {
		++gsPalAddMiss;
		return false;
	}
	struct GsNative b;
	gsnBegin(&b, cpu, gba);
	uint32_t* r = b.r;
	unsigned passes = 0;
	bool more = true;
	while (more) {
		bool vram = _bgVram16(r[2]);
		if (!_palBlockOk(r[0]) || (!vram && !_palBlockOk(r[2]))) {
			++gsPalAddStops;
			gsPalAddStopR0 = r[0];
			gsPalAddStopR2 = r[2];
			break;
		}
		more = r[0] + 16 != r[14];
		int32_t load = _blockCost(&b, r[0], 4, true);
		int32_t copy = vram ? _vramStoreCost(&b, cpu, gba, b.cycles + load, 4) : _blockCost(&b, r[2], 4, false);
		int32_t cost = load + copy + 18 * b.p + _blockCost(&b, r[0], 4, false) + (more ? b.branch : 0);
		if (b.cycles + cost > cpu->nextEvent) {
			more = true;
			break;
		}
		_palLoad4(&b, gba, r[0]);
		if (vram) {
			_vramStore(&b, gba, r[2], 4, 4, copy);
		} else {
			_palStore4(&b, gba, r[2]);
		}
		r[2] += 16;
		int k;
		for (k = 4; k <= 7; ++k) {
			r[8] = r[k] + r[12];
			r[3] = r[1] & (r[8] >> 7);
			r[3] = (r[3] << 7) - r[3];
			r[k] = r[8] & r[3];
		}
		b.cycles += 16 * b.p;
		_palStore4(&b, gba, r[0]);
		r[0] += 16;
		gsnSubs(&b, r[0], r[14]);
		b.cycles += b.p;
		gsnBranch(&b, more);
		++passes;
	}
	if (!passes) {
		return false;
	}
	gsnEnd(&b, cpu, more ? pc : pc + GS_PALADD_WORDS * 4);
	gsPalAddPasses += passes;
	return true;
}

/* A byte back-copy found in several overlays (LZ decoders):
 *   L: ldrb r4, [r1, -r2]; strb r4, [r1], #1; subs r3, r3, #1; bne L
 * Whole passes from its head (arm.c: the first two opcodes) while they end
 * by the next event; RAM only.
 */

unsigned gsBackCopyBytes = 0;

__attribute__((noinline)) bool gsTryBackCopyJump(struct ARMCore* cpu) {
	uint32_t pc = cpu->gprs[ARM_PC] - WORD_SIZE_ARM;
	struct GBA* gba = (struct GBA*) cpu->master;
	if (!gsHleMixOutEnabled || !gsnUsable(cpu, gba) || !gsnIwram(pc) ||
	    !_sigAt(gba, pc, GS_SIG(4, 0x29C09A35u))) {
		return false;
	}
	struct GsNative b;
	gsnBegin(&b, cpu, gba);
	uint32_t* r = b.r;
	unsigned bytes = 0;
	bool more = true;
	while (more) {
		uint32_t from = r[1] - r[2];
		if (!gsnRam(from) || !gsnRam(r[1])) {
			break;
		}
		more = r[3] != 1;
		int32_t cost = 4 * b.p + 2 * b.ns + 3 + (gsnIwram(from) ? 0 : b.ew16) + (gsnIwram(r[1]) ? 0 : b.ew16) +
		               (more ? b.branch : 0);
		if (b.cycles + cost > cpu->nextEvent) {
			more = true;
			break;
		}
		r[4] = gsnLoad8(&b, from);
		gsnStore8(&b, r[1], r[4]);
		r[1] += 1;
		r[3] = gsnSubs(&b, r[3], 1);
		b.cycles += b.p;
		gsnBranch(&b, more);
		++bytes;
	}
	if (!bytes) {
		return false;
	}
	gsnEnd(&b, cpu, more ? pc : pc + 16);
	gsBackCopyBytes += bytes;
	return true;
}

/* A battle overlay's sprite blit (0x030063xx): for whole 8-pixel runs,
 *   0x03006448: 8x (ldrb r5, [r1], #1; strb r5, [r9], #1);
 *               add r9, r9, #56; subs ip, ip, #1; bne 0x03006448
 * (one 8x8 tile row a pass, ~2.7M instructions in the mini-boss's action
 * phase). One instruction at a time like _mixOutSteps from anywhere in the
 * block (arm.c: PC range and the opcode first); loads from RAM or ROM,
 * stores to RAM only, the exit at 0x03006494 the interpreter's.
 */
#define GS_ROWCOPY_PC 0x03006448u
#define GS_ROWCOPY_END 19

// A lossy 16-bit hint per instruction (gs_sig.h), for the quick opcode check.
static const uint16_t gsRowCopyCodeHint[] = {
	0xF1BF, 0x2437, 0xF1BF, 0x2437, 0xF1BF, 0x2437, 0xF1BF, 0x2437, 0xF1BF, 0x2437, 0xF1BF, 0x2437,
	0xF1BF, 0x2437, 0xF1BF, 0x2437, 0x324F, 0x3718, 0x4EAA,
};

unsigned gsRowCopySteps = 0;

static int _rowCopySteps(struct GsNative* b, struct ARMCore* cpu, int idx) {
	uint32_t* r = b->r;
	while (idx < GS_ROWCOPY_END) {
		if (b->cycles >= cpu->nextEvent) {
			return idx;
		}
		if (idx < 16) {
			if (!(idx & 1)) {
				// ldrb r5, [r1], #1
				if (!gsnReadable8(b, r[1])) {
					return idx;
				}
				r[5] = gsnLoad8Any(b, r[1]);
				r[1] += 1;
			} else {
				// strb r5, [r9], #1
				if (!gsnRam(r[9])) {
					return idx;
				}
				gsnStore8(b, r[9], r[5]);
				r[9] += 1;
			}
		} else if (idx == 16) {
			r[9] += 56;
			b->cycles += b->p;
		} else if (idx == 17) {
			r[12] = gsnSubs(b, r[12], 1);
			b->cycles += b->p;
		} else {
			gsnBranch(b, !b->z);
			if (!b->z) {
				idx = 0;
				continue;
			}
		}
		++idx;
	}
	return idx;
}

// Called (arm.c) anywhere in 0x03006448-0x03006490.
__attribute__((noinline)) bool gsTryRowCopyJump(struct ARMCore* cpu) {
	uint32_t pc = cpu->gprs[ARM_PC] - WORD_SIZE_ARM;
	struct GBA* gba = (struct GBA*) cpu->master;
	int idx = (pc - GS_ROWCOPY_PC) >> 2;
	// Other overlays at these addresses fail on the opcode, not the whole check.
	if (pc - GS_ROWCOPY_PC >= GS_ROWCOPY_END * 4 || gsHint16(cpu->prefetch[0]) != gsRowCopyCodeHint[idx] || !gsHleMixOutEnabled ||
	    !gsnUsable(cpu, gba) || !_sigAt(gba, GS_ROWCOPY_PC, GS_SIG(19, 0x0600E311u))) {
		return false;
	}
	struct GsNative b;
	gsnBegin(&b, cpu, gba);
	int32_t before = b.cycles;
	idx = _rowCopySteps(&b, cpu, idx);
	if (b.cycles == before) {
		return false;
	}
	gsnEnd(&b, cpu, GS_ROWCOPY_PC + idx * 4);
	++gsRowCopySteps;
	return true;
}

/* The same blit's transparent variant (another overlay at these addresses):
 *   0x03006450: 8x (ldrb r5, [r1], #1; cmp r5, #0; strbne r5, [r9, #k]);
 *               add r9, r9, #8; add r9, r9, #56; subs ip, ip, #1;
 *               bne 0x03006450
 * One instruction at a time like gsTryRowCopyJump; exit 0x030064C0.
 */
#define GS_KEYCOPY_PC 0x03006450u
#define GS_KEYCOPY_END 28

// A lossy 16-bit hint per instruction (gs_sig.h), for the quick opcode check.
static const uint16_t gsKeyCopyCodeHint[] = {
	0xF1BF, 0x5AC5, 0x6700, 0xF1BF, 0x5AC5, 0x0537, 0xF1BF, 0x5AC5, 0xA36F, 0xF1BF, 0x5AC5, 0x41A6,
	0xF1BF, 0x5AC5, 0xDFDE, 0xF1BF, 0x5AC5, 0x7E15, 0xF1BF, 0x5AC5, 0x1C4D, 0xF1BF, 0x5AC5, 0xBA84,
	0x87E8, 0x324F, 0x3718, 0xBEB7,
};

unsigned gsKeyCopySteps = 0;

static int _keyCopySteps(struct GsNative* b, struct ARMCore* cpu, int idx) {
	uint32_t* r = b->r;
	while (idx < GS_KEYCOPY_END) {
		if (b->cycles >= cpu->nextEvent) {
			return idx;
		}
		if (idx < 24) {
			switch (idx % 3) {
			case 0: // ldrb r5, [r1], #1
				if (!gsnReadable8(b, r[1])) {
					return idx;
				}
				r[5] = gsnLoad8Any(b, r[1]);
				r[1] += 1;
				break;
			case 1: // cmp r5, #0
				gsnSubs(b, r[5], 0);
				b->cycles += b->p;
				break;
			default: // strbne r5, [r9, #k]
				if (b->z) {
					b->cycles += b->p;
				} else {
					uint32_t address = r[9] + idx / 3;
					if (!gsnRam(address)) {
						return idx;
					}
					gsnStore8(b, address, r[5]);
				}
				break;
			}
		} else if (idx == 24) {
			r[9] += 8;
			b->cycles += b->p;
		} else if (idx == 25) {
			r[9] += 56;
			b->cycles += b->p;
		} else if (idx == 26) {
			r[12] = gsnSubs(b, r[12], 1);
			b->cycles += b->p;
		} else {
			gsnBranch(b, !b->z);
			if (!b->z) {
				idx = 0;
				continue;
			}
		}
		++idx;
	}
	return idx;
}

// Called (arm.c) anywhere in 0x03006450-0x030064BC.
__attribute__((noinline)) bool gsTryKeyCopyJump(struct ARMCore* cpu) {
	uint32_t pc = cpu->gprs[ARM_PC] - WORD_SIZE_ARM;
	struct GBA* gba = (struct GBA*) cpu->master;
	int idx = (pc - GS_KEYCOPY_PC) >> 2;
	if (pc - GS_KEYCOPY_PC >= GS_KEYCOPY_END * 4 || gsHint16(cpu->prefetch[0]) != gsKeyCopyCodeHint[idx] || !gsHleMixOutEnabled ||
	    !gsnUsable(cpu, gba) || !_sigAt(gba, GS_KEYCOPY_PC, GS_SIG(28, 0x8D7259FBu))) {
		return false;
	}
	struct GsNative b;
	gsnBegin(&b, cpu, gba);
	int32_t before = b.cycles;
	idx = _keyCopySteps(&b, cpu, idx);
	if (b.cycles == before) {
		return false;
	}
	gsnEnd(&b, cpu, GS_KEYCOPY_PC + idx * 4);
	++gsKeyCopySteps;
	return true;
}

/* A run-length fill in a battle overlay (seen at 0x03006620; found by its
 * opcodes): bytes above 0xDF skip that many minus 0xDF destination bytes,
 * the others store the fill byte r2, until a zero byte:
 *   L: subs r3, r3, #0xDF; addhi r1, r1, r3; strbls r2, [r1], #1;
 *      ldrb r3, [r0], #1; cmp r3, #0; bne L
 * Whole passes from the head (arm.c: its first two opcodes) while they end
 * by the next event; loads from RAM or ROM, stores to RAM only.
 */

unsigned gsSkipFillPasses = 0;

__attribute__((noinline)) bool gsTrySkipFillJump(struct ARMCore* cpu) {
	uint32_t pc = cpu->gprs[ARM_PC] - WORD_SIZE_ARM;
	struct GBA* gba = (struct GBA*) cpu->master;
	if (!gsHleMixOutEnabled || !gsnUsable(cpu, gba) || !gsnIwram(pc) ||
	    !_sigAt(gba, pc, GS_SIG(6, 0x7FE4BB17u))) {
		return false;
	}
	struct GsNative b;
	gsnBegin(&b, cpu, gba);
	uint32_t* r = b.r;
	unsigned passes = 0;
	bool more = true;
	while (more) {
		uint32_t d = r[3] - 0xDF;
		bool hi = r[3] > 0xDF; // subs: C && !Z
		uint32_t to = hi ? r[1] + d : r[1];
		if ((!hi && !gsnRam(to)) || !gsnReadable8(&b, r[0])) {
			break;
		}
		int32_t cost = 4 * b.p + (hi ? b.p : b.p + b.ns + 1 + (gsnIwram(to) ? 0 : b.ew16)) + b.p + b.ns +
		               gsnLoad8Wait(&b, r[0]);
		uint32_t next;
		if (gsnRam(r[0])) {
			next = *gsnByte(&b, r[0]);
		} else {
			next = ((uint8_t*) b.mem->rom)[r[0] & (GBA_SIZE_ROM0 - 1)];
		}
		more = next != 0;
		if (more) {
			cost += b.branch;
		}
		if (b.cycles + cost > cpu->nextEvent) {
			more = true;
			break;
		}
		// subs; addhi; strbls
		gsnSubs(&b, r[3], 0xDF);
		r[3] = d;
		b.cycles += b.p;
		if (hi) {
			r[1] += d;
			b.cycles += 2 * b.p;
		} else {
			b.cycles += b.p;
			gsnStore8(&b, r[1], r[2]);
			r[1] += 1;
		}
		// ldrb; cmp; bne
		r[3] = gsnLoad8Any(&b, r[0]);
		r[0] += 1;
		gsnSubs(&b, r[3], 0);
		b.cycles += b.p;
		gsnBranch(&b, more);
		++passes;
	}
	if (!passes) {
		return false;
	}
	gsnEnd(&b, cpu, more ? pc : pc + 6 * 4);
	gsSkipFillPasses += passes;
	return true;
}
