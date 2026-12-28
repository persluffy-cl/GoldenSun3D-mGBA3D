/* Native fast path for Golden Sun's "format 2" graphics decompressor.
 *
 * In battle the game loads an ARM routine into IWRAM at 0x03006000 that
 * decompresses sprite graphics: a bit stream of literals (two nibbles, each
 * coded as an index into a 16-entry move-to-front list kept in r10:r11) and
 * back-references (variable-length length, 5-bit / 12-bit / adaptive-width
 * offset). The battle PC profile showed it as >=17% of all interpreted work.
 *
 * Same approach as the memcpy fast path in video.c: hook the loop head
 * (0x03006108), where the whole decoder state lives in registers, decode
 * whole tokens natively, stop at the next scheduled event exactly like the
 * interpreter would (PC left at the loop head), and hand the epilogue back to
 * the interpreter. The code is only trusted when the full routine in IWRAM
 * matches the bytes below.
 *
 * GS_DECOMP_SHADOW builds never redirect the CPU: they decode every call
 * natively into a host buffer at entry and compare it with what the
 * interpreter actually wrote, at the routine's own epilogue.
 */
#include <mgba/internal/arm/isa-inlines.h>
#include <mgba/internal/gba/gba.h>
#include <mgba/internal/gba/memory.h>

#include <stdio.h>
#include <string.h>

#include "gs_sig.h"

#define GS_FMT2_BASE 0x03006000u
#define GS_FMT2_LOOP 0x03006108u // lsrs r2, r2, #1 -- next token
#define GS_FMT2_EXIT 0x030062F0u // end-of-stream epilogue
#define GS_FMT2_POP 0x030062F8u  // pop {r5-r11, lr}, r0 = bytes written

// 0x03006000-0x030064EB (the routine Golden Sun copies to IWRAM), checked by
// its signature (gs_sig.h): 315 words.
#define GS_FMT2_WORDS 315
#define GS_FMT2_SIG 0xBA904E8Au
#define GS_FMT2_HINT0 0x113Du

bool gsHleDecompEnabled = true;
unsigned gsDecompJumps = 0;
unsigned gsDecompCalls = 0;
#if defined(GS_DIAGNOSTICS) || defined(GS_PERF_LOG)
// Bytes produced by the fast path this frame, read and reset by gsHistoryPush.
int gsDecompFastBytes = 0;
#endif

static bool gsFmt2CodeMatches(struct GBA* gba) {
	return gsSig32((const uint8_t*) gba->memory.iwram + (GS_FMT2_BASE & (GBA_SIZE_IWRAM - 1)), GS_FMT2_WORDS) ==
	    GS_FMT2_SIG;
}

// The routine's registers at the loop head: r0 = source, r1 = last byte
// written, r2 = bit buffer (r4 + 16 valid bits), r9 = destination + 32,
// r10:r11 = move-to-front list of nibbles (entry 0 in r11's low nibble).
struct GsFmt2 {
	uint32_t r[10];
	uint64_t mtf;
};

// Shadow builds write the output here instead of to the GBA bus.
struct GsFmt2Out {
	uint8_t* buf;
	uint32_t base;
	uint32_t cap;
	uint32_t written;
	bool overflow;
};

static inline uint32_t _fmt2Bit(struct GsFmt2* s) {
	uint32_t bit = s->r[2] & 1;
	s->r[2] >>= 1;
	return bit;
}

static inline void _fmt2Refill(struct ARMCore* cpu, struct GsFmt2* s, int* cycles) {
	// ldrh r3, [r0], #2; add r4, r4, #16; orr r2, r2, r3, lsl r4
	s->r[3] = cpu->memory.load16(cpu, s->r[0], cycles);
	s->r[0] += 2;
	s->r[4] += 16;
	uint32_t shift = s->r[4] & 0xFF;
	s->r[2] |= shift < 32 ? s->r[3] << shift : 0;
}

static inline uint32_t _fmt2Mtf(struct GsFmt2* s, unsigned index) {
	uint64_t list = s->mtf;
	uint32_t value = (list >> (index * 4)) & 0xF;
	if (index) {
		uint64_t below = list & ((1ULL << (index * 4)) - 1);
		uint64_t above = index < 15 ? list & ~((1ULL << (index * 4 + 4)) - 1) : 0;
		s->mtf = above | (below << 4) | value;
	}
	return value;
}

// Instructions the interpreter runs for one move-to-front table entry,
// including the jump in and the return (branches counted separately).
static const uint8_t gsFmt2MtfInstrs[16] = { 2, 5, 5, 5, 5, 5, 5, 3, 5, 9, 9, 9, 9, 9, 9, 8 };
static const uint8_t gsFmt2MtfBranches[16] = { 1, 1, 1, 1, 1, 1, 1, 1, 1, 2, 2, 2, 2, 2, 2, 2 };

static inline uint32_t _fmt2Read8(struct ARMCore* cpu, struct GsFmt2Out* out, uint32_t address, int* cycles) {
	if (out) {
		uint32_t offset = address - out->base;
		if (offset < out->written) {
			return out->buf[offset];
		}
		return cpu->memory.load8(cpu, address, NULL);
	}
	return cpu->memory.load8(cpu, address, cycles);
}

static inline void _fmt2Write8(struct ARMCore* cpu, struct GsFmt2Out* out, uint32_t address, uint32_t value, int* cycles) {
	if (out) {
		uint32_t offset = address - out->base;
		if (offset < out->cap) {
			out->buf[offset] = value;
			if (offset >= out->written) {
				out->written = offset + 1;
			}
		} else {
			out->overflow = true;
		}
		return;
	}
	cpu->memory.store8(cpu, address, (int8_t) value, cycles);
}

// Decodes one token starting at the loop head. Returns false when the
// end-of-stream code was read: the state is then exactly what the routine
// has when it reaches GS_FMT2_EXIT (r2/r4 not yet advanced past it).
static inline bool _fmt2Token(struct ARMCore* cpu, struct GsFmt2* s, struct GsFmt2Out* out, int* cycles) {
	int instrs = 0;
	int branches = 0;
	int* bus = out ? NULL : cycles;
	instrs += 2; // lsrs, bcs
	if (_fmt2Bit(s)) {
		// Literal: two nibbles through the move-to-front list.
		++branches;
		instrs += 3; // push {r5, r9}, lsrs, bcc
		unsigned k1, k2;
		if (_fmt2Bit(s)) {
			k1 = s->r[2] & 3;
			k2 = (s->r[2] >> 2) & 3;
			s->r[2] >>= 4;
			s->r[4] -= 6;
		} else {
			++branches;
			instrs += 2;
			if (_fmt2Bit(s)) {
				k1 = s->r[2] & 7;
				k2 = (s->r[2] >> 3) & 7;
				s->r[2] >>= 6;
				s->r[4] -= 9;
			} else {
				++branches;
				k1 = s->r[2] & 15;
				k2 = (s->r[2] >> 4) & 15;
				s->r[2] >>= 8;
				s->r[4] -= 11;
			}
			++instrs; // b 0x3006100
			++branches;
		}
		uint32_t lo = _fmt2Mtf(s, k1);
		uint32_t hi = _fmt2Mtf(s, k2);
		s->r[8] = hi;
		instrs += 4 + 5 + 4 + gsFmt2MtfInstrs[k1] + gsFmt2MtfInstrs[k2];
		branches += 2 + gsFmt2MtfBranches[k1] + gsFmt2MtfBranches[k2];
		if ((int32_t) s->r[4] < 0) {
			instrs += 4; // ldrh, add, orr, bx
			branches += 2;
			_fmt2Refill(cpu, s, bus);
		}
		++s->r[1];
		_fmt2Write8(cpu, out, s->r[1], lo | (hi << 4), bus);
		instrs += 2 + 2; // strb, pop {r5, r9} (+2 for its loads)
		if (!out) {
			*cycles += instrs * (1 + cpu->memory.activeSeqCycles32) + branches * (2 + cpu->memory.activeNonseqCycles32 + cpu->memory.activeSeqCycles32);
		}
		return true;
	}

	// Back-reference length: unary prefix, then 2 or 7 extra bits.
	bool refillCheck = true;
	instrs += 2;
	if (!_fmt2Bit(s)) {
		++branches;
		instrs += 2;
		s->r[4] -= 2;
		s->r[5] = 1;
		refillCheck = false;
	} else if ((instrs += 2), !_fmt2Bit(s)) {
		branches += 2;
		instrs += 3;
		s->r[4] -= 3;
		s->r[5] = 2;
		refillCheck = false;
	} else if ((instrs += 2), !_fmt2Bit(s)) {
		++branches;
		instrs += 3;
		s->r[4] -= 4;
		s->r[5] = 3;
	} else if ((instrs += 2), !_fmt2Bit(s)) {
		++branches;
		instrs += 3;
		s->r[4] -= 5;
		s->r[5] = 4;
	} else if ((instrs += 2), _fmt2Bit(s)) {
		++branches;
		instrs += 3; // ands, lsr, beq
		s->r[5] = s->r[2] & 3;
		s->r[2] >>= 2;
		if (s->r[5]) {
			instrs += 3;
			s->r[5] += 6;
			s->r[4] -= 8;
		} else {
			++branches;
			instrs += 2; // ands, beq
			s->r[5] = s->r[2] & 0x7F;
			if (!s->r[5]) {
				if (!out) {
					*cycles += instrs * (1 + cpu->memory.activeSeqCycles32) + branches * (2 + cpu->memory.activeNonseqCycles32 + cpu->memory.activeSeqCycles32);
				}
				return false;
			}
			instrs += 4;
			s->r[5] += 9;
			s->r[2] >>= 7;
			s->r[4] -= 15;
		}
	} else if ((instrs += 2), !_fmt2Bit(s)) {
		++branches;
		instrs += 3;
		s->r[4] -= 7;
		s->r[5] = 5;
	} else {
		instrs += 3;
		s->r[4] -= 7;
		s->r[5] = 6;
	}
	if (refillCheck) {
		++branches; // bpl or blmi, both taken
		if ((int32_t) s->r[4] < 0) {
			instrs += 5; // sub lr, ldrh, add, orr, bx
			++branches;
			_fmt2Refill(cpu, s, bus);
		}
	}

	// Offset: 5 bits, or 12 bits until 33 bytes are written... see below.
	instrs += 2;
	if (_fmt2Bit(s)) {
		instrs += 3;
		s->r[6] = s->r[2] & 0x1F;
		s->r[4] -= 6;
		s->r[2] >>= 5;
	} else {
		++branches;
		instrs += 3; // sub, cmp, bcc
		s->r[6] = s->r[1] - s->r[9];
		if (s->r[6] >= 0x800) {
			// Also taken while fewer than 33 bytes are written (r6 wraps).
			instrs += 6;
			++branches;
			s->r[6] = (s->r[2] & 0xFFF) + 32;
			s->r[2] >>= 12;
			s->r[4] -= 13;
		} else {
			// Offset width = bit length of (bytes written - 33).
			++branches;
			uint32_t width = 0;
			uint32_t v = s->r[6];
			while (v) {
				++width;
				v >>= 1;
			}
			instrs += 2 + 3 * (11 - width) + 8;
			branches += 2;
			s->r[7] = width;
			s->r[6] = (s->r[2] & ((1u << width) - 1)) + 32;
			s->r[2] >>= width;
			s->r[4] = s->r[4] - 1 - width;
		}
	}
	++instrs; // blmi
	if ((int32_t) s->r[4] < 0) {
		instrs += 4;
		branches += 2;
		_fmt2Refill(cpu, s, bus);
	}

	// Copy r5 + 1 bytes, one at a time (overlapping copies repeat data).
	uint32_t count = s->r[5] + 1;
	uint32_t i;
	for (i = 0; i < count; ++i) {
		s->r[7] = _fmt2Read8(cpu, out, s->r[1] - s->r[6], bus);
		++s->r[1];
		_fmt2Write8(cpu, out, s->r[1], s->r[7], bus);
	}
	s->r[5] = 0;
	instrs += 2 * count + 2 * (count - 1) + 2;
	branches += count / 2 + 1;
	if (!out) {
		*cycles += instrs * (1 + cpu->memory.activeSeqCycles32) + branches * (2 + cpu->memory.activeNonseqCycles32 + cpu->memory.activeSeqCycles32);
	}
	return true;
}

#ifdef GS_DECOMP_SHADOW
#define GS_FMT2_SHADOW_CAP 0x10000
#define GS_FMT2_SHADOW_LOG 40
static uint8_t gsFmt2ShadowBuf[GS_FMT2_SHADOW_CAP];
static struct GsFmt2Out gsFmt2ShadowOut;
static bool gsFmt2ShadowPending = false;
static uint32_t gsFmt2ShadowSrc;
static uint32_t gsFmt2ShadowDst;
static unsigned gsFmt2ShadowChecked = 0;
static unsigned gsFmt2ShadowMismatch = 0;
static unsigned gsFmt2ShadowSkipped = 0;
static unsigned gsFmt2ShadowBytes = 0;
static unsigned gsFmt2ShadowLoopHits = 0;
static unsigned gsFmt2ShadowEntryHits = 0;
static unsigned gsFmt2ShadowPrefetchMiss = 0;
static unsigned gsFmt2ShadowCodeMiss = 0;
static int gsFmt2ShadowFirstBadWord = -1;
static uint32_t gsFmt2ShadowBadValue = 0;
static char gsFmt2ShadowLog[GS_FMT2_SHADOW_LOG][96];
static int gsFmt2ShadowLogCount = 0;

static void _fmt2ShadowNote(const char* line) {
	if (gsFmt2ShadowLogCount < GS_FMT2_SHADOW_LOG) {
		strncpy(gsFmt2ShadowLog[gsFmt2ShadowLogCount], line, sizeof(gsFmt2ShadowLog[0]) - 1);
		++gsFmt2ShadowLogCount;
	}
}

// At entry: run the whole decode natively into the shadow buffer, starting
// from the routine's own prologue state.
static void _fmt2ShadowEntry(struct ARMCore* cpu) {
	struct GsFmt2 s;
	memset(&s, 0, sizeof(s));
	uint32_t src = cpu->gprs[0];
	uint32_t dst = cpu->gprs[1];
	if (cpu->memory.load8(cpu, src, NULL) != 2) {
		return;
	}
	s.r[0] = src + 1;
	s.r[1] = dst - 1;
	s.r[9] = dst + 32;
	if (s.r[0] & 1) {
		s.r[2] = cpu->memory.load8(cpu, s.r[0], NULL);
		++s.r[0];
		s.r[4] = 8 - 16;
	} else {
		s.r[4] = 0 - 16;
	}
	_fmt2Refill(cpu, &s, NULL);
	s.mtf = 0xFEDCBA9876543210ULL;

	gsFmt2ShadowOut.buf = gsFmt2ShadowBuf;
	gsFmt2ShadowOut.base = dst;
	gsFmt2ShadowOut.cap = GS_FMT2_SHADOW_CAP;
	gsFmt2ShadowOut.written = 0;
	gsFmt2ShadowOut.overflow = false;
	int unused = 0;
	while (_fmt2Token(cpu, &s, &gsFmt2ShadowOut, &unused)) {
		if (gsFmt2ShadowOut.overflow) {
			break;
		}
	}
	if (gsFmt2ShadowOut.overflow) {
		++gsFmt2ShadowSkipped;
		return;
	}
	gsFmt2ShadowSrc = src;
	gsFmt2ShadowDst = dst;
	gsFmt2ShadowPending = true;
}

// At the epilogue's pop: r0 = bytes written; compare with the shadow.
static void _fmt2ShadowExit(struct ARMCore* cpu) {
	gsFmt2ShadowPending = false;
	++gsFmt2ShadowChecked;
	uint32_t length = cpu->gprs[0];
	uint32_t predicted = gsFmt2ShadowOut.written;
	gsFmt2ShadowBytes += length;
	char line[96];
	uint32_t i;
	uint32_t firstDiff = 0xFFFFFFFF;
	uint32_t n = length < predicted ? length : predicted;
	for (i = 0; i < n; ++i) {
		if (cpu->memory.load8(cpu, gsFmt2ShadowDst + i, NULL) != gsFmt2ShadowBuf[i]) {
			firstDiff = i;
			break;
		}
	}
	if (length != predicted || firstDiff != 0xFFFFFFFF) {
		++gsFmt2ShadowMismatch;
		snprintf(line, sizeof(line), "MISMATCH src=%08X dst=%08X len=%u predicted=%u firstDiff=%d\n", gsFmt2ShadowSrc,
			gsFmt2ShadowDst, length, predicted, (int) firstDiff);
		_fmt2ShadowNote(line);
	} else if (gsFmt2ShadowChecked <= 10) {
		snprintf(line, sizeof(line), "ok src=%08X dst=%08X len=%u\n", gsFmt2ShadowSrc, gsFmt2ShadowDst, length);
		_fmt2ShadowNote(line);
	}
}
#endif

// Called before every ARM-mode step (arm.c). Returns true when it ran the
// decoder natively; the CPU is then either still at the loop head (stopped
// for an event) or at the epilogue.
bool gsTryDecompJump(struct ARMCore* cpu) {
	uint32_t pc = cpu->gprs[ARM_PC];
#ifdef GS_DECOMP_SHADOW
	if (pc == GS_FMT2_LOOP + WORD_SIZE_ARM) {
		++gsFmt2ShadowLoopHits;
	}
	// Between steps ARM_PC is one word past the next instruction.
	if (pc == GS_FMT2_BASE + WORD_SIZE_ARM) {
		++gsFmt2ShadowEntryHits;
		if (gsHint16(cpu->prefetch[0]) != GS_FMT2_HINT0) {
			++gsFmt2ShadowPrefetchMiss;
		} else if (!gsFmt2CodeMatches((struct GBA*) cpu->master)) {
			++gsFmt2ShadowCodeMiss;
		} else {
			_fmt2ShadowEntry(cpu);
		}
	} else if (pc == GS_FMT2_POP + WORD_SIZE_ARM && gsFmt2ShadowPending && cpu->prefetch[0] == 0xE8BD4FE0) {
		_fmt2ShadowExit(cpu);
	}
	return false;
#else
	if (pc != GS_FMT2_LOOP + WORD_SIZE_ARM || !gsHleDecompEnabled) {
		return false;
	}
	struct GBA* gba = (struct GBA*) cpu->master;
	if (cpu->gprs[12] != 15 || !gsFmt2CodeMatches(gba)) {
		return false;
	}
	struct GsFmt2 s;
	int k;
	for (k = 0; k < 10; ++k) {
		s.r[k] = cpu->gprs[k];
	}
	s.mtf = ((uint64_t) (uint32_t) cpu->gprs[10] << 32) | (uint32_t) cpu->gprs[11];
	uint32_t startDst = s.r[1];
	bool more;
	do {
		int cycles = 0;
		more = _fmt2Token(cpu, &s, NULL, &cycles);
		cpu->cycles += cycles;
	} while (more && cpu->cycles < cpu->nextEvent);

	for (k = 0; k < 10; ++k) {
		cpu->gprs[k] = s.r[k];
	}
	cpu->gprs[10] = (uint32_t) (s.mtf >> 32);
	cpu->gprs[11] = (uint32_t) s.mtf;
	++gsDecompJumps;
#if defined(GS_DIAGNOSTICS) || defined(GS_PERF_LOG)
	gsDecompFastBytes += s.r[1] - startDst;
#else
	(void) startDst;
#endif
	if (!more) {
		// Flags as the routine has them at "beq 0x30062f0": ands gave zero,
		// C still set by the last lsrs, nothing has overflowed.
		cpu->cpsr.n = 0;
		cpu->cpsr.z = 1;
		cpu->cpsr.c = 1;
		cpu->cpsr.v = 0;
		cpu->gprs[ARM_PC] = GS_FMT2_EXIT;
		cpu->cycles += ARMWritePC(cpu);
		++gsDecompCalls;
	}
	return true;
#endif
}

void gsDumpDecompInfo(FILE* f) {
#ifdef GS_DECOMP_SHADOW
	fprintf(f, "# decomp fmt2 SHADOW: checked=%u mismatch=%u skipped=%u bytes=%u\n", gsFmt2ShadowChecked,
		gsFmt2ShadowMismatch, gsFmt2ShadowSkipped, gsFmt2ShadowBytes);
	fprintf(f, "# decomp fmt2 hooks: loopHead=%u entry=%u prefetchMiss=%u codeMiss=%u firstBadWord=%d (%08X)\n",
		gsFmt2ShadowLoopHits, gsFmt2ShadowEntryHits, gsFmt2ShadowPrefetchMiss, gsFmt2ShadowCodeMiss,
		gsFmt2ShadowFirstBadWord, gsFmt2ShadowBadValue);
	int i;
	for (i = 0; i < gsFmt2ShadowLogCount; ++i) {
		fprintf(f, "#   %s", gsFmt2ShadowLog[i]);
	}
#else
	fprintf(f, "# decomp fmt2: enabled=%d calls=%u jumps=%u\n", gsHleDecompEnabled, gsDecompCalls, gsDecompJumps);
#endif
}

/* La Edad Perdida loads the same routine (byte for byte, same signature) at
 * 0x03005304 when it changes areas (entering or leaving a town). There it
 * runs through gs_gen/gs2_fmt2.inc (tools/gen_arm_native.py): every
 * instruction exactly as the interpreter, stopping at the next event on any
 * of them, so registers, flags, the stack, memory and cycle counts all stay
 * the interpreter's (unlike GS1's token fast path above, kept as it was).
 * Entered at the routine's start, at its token loop head, or where it last
 * stopped for an event (gsGs2Fmt2ResumePc, compared by arm.c) while IWRAM
 * can't have changed (gsIwramWriteGen, gba/memory.c).
 */
#include "../arm/gs-fastmem.h"

extern uint32_t gsIwramWriteGen;

// Shifts by register (isa-arm.c's _shiftLSL & co.): value, then shifter carry.
static inline uint32_t _aLslR(uint32_t v, uint32_t s, bool c, uint32_t* co) {
	if (!s) {
		*co = c;
		return v;
	}
	if (s < 32) {
		*co = (v >> (32 - s)) & 1;
		return v << s;
	}
	*co = s == 32 ? v & 1 : 0;
	return 0;
}

static inline uint32_t _aLsrR(uint32_t v, uint32_t s, bool c, uint32_t* co) {
	if (!s) {
		*co = c;
		return v;
	}
	if (s < 32) {
		*co = (v >> (s - 1)) & 1;
		return v >> s;
	}
	*co = s == 32 ? v >> 31 : 0;
	return 0;
}

static inline uint32_t _aAsrR(uint32_t v, uint32_t s, bool c, uint32_t* co) {
	if (!s) {
		*co = c;
		return v;
	}
	if (s < 32) {
		*co = (v >> (s - 1)) & 1;
		return (uint32_t) ((int32_t) v >> s);
	}
	*co = v >> 31;
	return v >> 31 ? 0xFFFFFFFFu : 0;
}

static inline uint32_t _aRorR(uint32_t v, uint32_t s, bool c, uint32_t* co) {
	if (!s) {
		*co = c;
		return v;
	}
	s &= 31;
	if (!s) {
		*co = v >> 31;
		return v;
	}
	*co = (v >> (s - 1)) & 1;
	return (v >> s) | (v << (32 - s));
}

#include "gs_gen/gs2_fmt2.inc"
#include "gs_gen/gs2_lz01.inc"
#include "gs_gen/gs2_menurot.inc"
#include "gs_gen/gs2_mtf4.inc"
#include "gs_gen/gs1_flaglz.inc"
#include "gs_gen/gs1_mapjoin.inc"
#include "gs_gen/gs1_relocate.inc"

// The generated natives (tools/gen_arm_native.py, position independent:
// the game's overlays load these routines at different addresses by area),
// entered cold only at loop heads, found by their opcode (arm.c marks those
// opcodes): the routine's base is then the PC minus the entry's offset,
// checked by its first word's hint and then its whole signature (that once
// per base while IWRAM can't have changed, gsIwramWriteGen).
struct GsArmGen {
	bool (*run)(struct ARMCore* cpu, uint32_t pc, uint32_t base);
	uint32_t words;
	uint32_t sig;
	uint16_t hint0;
	uint32_t entry[3]; // offsets from the base, 0 for none
	uint16_t hint[3];
};
static const struct GsArmGen gsArmGens[] = {
	{ _armGenGs2Fmt2, GS_ARMGEN_GS2FMT2_WORDS, GS_ARMGEN_GS2FMT2_SIG, GS_ARMGEN_GS2FMT2_HINT_0,
	  { GS_ARMGEN_GS2FMT2_AT_108 }, { GS_ARMGEN_GS2FMT2_HINT_108 } },
	{ _armGenGs2Lz01, GS_ARMGEN_GS2LZ01_WORDS, GS_ARMGEN_GS2LZ01_SIG, GS_ARMGEN_GS2LZ01_HINT_0,
	  { GS_ARMGEN_GS2LZ01_AT_48, GS_ARMGEN_GS2LZ01_AT_258, GS_ARMGEN_GS2LZ01_AT_270 },
	  { GS_ARMGEN_GS2LZ01_HINT_48, GS_ARMGEN_GS2LZ01_HINT_258, GS_ARMGEN_GS2LZ01_HINT_270 } },
	// Not a decompressor: the rotate / scale tile drawer the menu opens with.
	{ _armGenGs2MenuRot, GS_ARMGEN_GS2MENUROT_WORDS, GS_ARMGEN_GS2MENUROT_SIG, GS_ARMGEN_GS2MENUROT_HINT_0,
	  { GS_ARMGEN_GS2MENUROT_AT_10, GS_ARMGEN_GS2MENUROT_AT_34 },
	  { GS_ARMGEN_GS2MENUROT_HINT_10, GS_ARMGEN_GS2MENUROT_HINT_34 } },
	// The menu's 4-bit move-to-front decoder (its graphics on each move).
	{ _armGenGs2Mtf4, GS_ARMGEN_GS2MTF4_WORDS, GS_ARMGEN_GS2MTF4_SIG, GS_ARMGEN_GS2MTF4_HINT_0,
	  { GS_ARMGEN_GS2MTF4_AT_C, GS_ARMGEN_GS2MTF4_AT_44, GS_ARMGEN_GS2MTF4_AT_58 },
	  { GS_ARMGEN_GS2MTF4_HINT_C, GS_ARMGEN_GS2MTF4_HINT_44, GS_ARMGEN_GS2MTF4_HINT_58 } },
	// The flag-byte LZ with whole literal blocks, in both games.
	{ _armGenGs1FlagLz, GS_ARMGEN_GS1FLAGLZ_WORDS, GS_ARMGEN_GS1FLAGLZ_SIG, GS_ARMGEN_GS1FLAGLZ_HINT_0,
	  { GS_ARMGEN_GS1FLAGLZ_AT_4, GS_ARMGEN_GS1FLAGLZ_AT_C0 },
	  { GS_ARMGEN_GS1FLAGLZ_HINT_4, GS_ARMGEN_GS1FLAGLZ_HINT_C0 } },
	// Not decompressors: both games' room tile map builder and overlay relocation.
	{ _armGenGs1MapJoin, GS_ARMGEN_GS1MAPJOIN_WORDS, GS_ARMGEN_GS1MAPJOIN_SIG, GS_ARMGEN_GS1MAPJOIN_HINT_0,
	  { GS_ARMGEN_GS1MAPJOIN_AT_18, GS_ARMGEN_GS1MAPJOIN_AT_54 },
	  { GS_ARMGEN_GS1MAPJOIN_HINT_18, GS_ARMGEN_GS1MAPJOIN_HINT_54 } },
	{ _armGenGs1Relocate, GS_ARMGEN_GS1RELOCATE_WORDS, GS_ARMGEN_GS1RELOCATE_SIG, GS_ARMGEN_GS1RELOCATE_HINT_0,
	  { GS_ARMGEN_GS1RELOCATE_AT_24 }, { GS_ARMGEN_GS1RELOCATE_HINT_24 } },
};
#define GS_ARMGENS (sizeof(gsArmGens) / sizeof(*gsArmGens))
static uint32_t gsArmGenOkBase[GS_ARMGENS], gsArmGenOkGen[GS_ARMGENS];

// ARM_PC (one word ahead) where the last run stopped inside its routine, 0
// for none, and which native that was (arm.c compares the PC).
uint32_t gsGs2Fmt2ResumePc = 0;
static uint32_t gsArmGenResumeGen;
static const struct GsArmGen* gsArmGenResume;
static uint32_t gsArmGenResumeBase;
unsigned gsGs2Fmt2Runs = 0;

#ifdef GS_PERF_LOG
// Lockstep check (perf builds, sdmc:/3ds/mgba/armcheck.on): each run of a
// native is redone by the interpreter alone from the same state up to the
// same cycle count, and armcheck.log gets the first differences (registers,
// flags, cycles, pipeline, the bytes around r1, the output pointer). The
// interpreter's run is kept.
extern void gsArmStep1(struct ARMCore* cpu);
static int gsArmCheckOn = 0;
unsigned gsArmChecks, gsArmCheckBad;
static struct ARMCore gsArmCheckIn, gsArmCheckNat;
static uint8_t gsArmCheckBytes[0x10000];

// armcheck.on "2": one instruction at a time (the native with nextEvent one
// cycle ahead runs exactly one), each against one interpreter step; the first
// instruction that differs is logged with its opcode, then checks stop.
static bool _armSteppedCheck(struct ARMCore* cpu, const struct GsArmGen* g, uint32_t pc, uint32_t base) {
	const int32_t ne = cpu->nextEvent;
	unsigned steps = 0;
	while (cpu->cycles < ne && cpu->gprs[ARM_PC] - WORD_SIZE_ARM - base < g->words * 4u && steps < 100000) {
		uint32_t at = cpu->gprs[ARM_PC] - WORD_SIZE_ARM;
		uint32_t op = cpu->prefetch[0];
		gsArmCheckIn = *cpu;
		cpu->nextEvent = cpu->cycles + 1;
		bool ran = g->run(cpu, at, base);
		cpu->nextEvent = ne;
		gsArmCheckNat = *cpu;
		*cpu = gsArmCheckIn;
		gsArmStep1(cpu);
		++steps;
		if (!ran) {
			continue; // the interpreter's own instruction (stop_before)
		}
		char d[400];
		int n = 0;
		int i;
		for (i = 0; i < 16; ++i) {
			if (cpu->gprs[i] != gsArmCheckNat.gprs[i] && n < (int) sizeof(d) - 40) {
				n += snprintf(d + n, sizeof(d) - n, " r%d %08X/%08X", i, (unsigned) gsArmCheckNat.gprs[i], (unsigned) cpu->gprs[i]);
			}
		}
		if (cpu->cpsr.packed != gsArmCheckNat.cpsr.packed) {
			n += snprintf(d + n, sizeof(d) - n, " cpsr %08X/%08X", (unsigned) gsArmCheckNat.cpsr.packed, (unsigned) cpu->cpsr.packed);
		}
		if (cpu->cycles != gsArmCheckNat.cycles) {
			n += snprintf(d + n, sizeof(d) - n, " cyc %d/%d", (int) (gsArmCheckNat.cycles - gsArmCheckIn.cycles), (int) (cpu->cycles - gsArmCheckIn.cycles));
		}
		if (n) {
			++gsArmCheckBad;
			FILE* f = fopen("sdmc:/3ds/mgba/armcheck.log", "a");
			if (f) {
				fprintf(f, "STEP %08X (+%X) op %08X; native/interp:%s\n", (unsigned) at, (unsigned) (at - base), (unsigned) op, d);
				fclose(f);
			}
			gsArmCheckOn = 0;
			break;
		}
	}
	++gsArmChecks;
	(void) pc;
	return steps > 0;
}

static bool _armChecked(struct ARMCore* cpu, const struct GsArmGen* g, uint32_t pc, uint32_t base) {
	if (gsArmCheckOn == 2) {
		return _armSteppedCheck(cpu, g, pc, base);
	}
	gsArmCheckIn = *cpu;
	uint32_t dst0 = cpu->gprs[1];
	if (!g->run(cpu, pc, base)) {
		return false;
	}
	gsArmCheckNat = *cpu;
	uint32_t dst1 = cpu->gprs[1];
	uint32_t len = dst1 - dst0 < sizeof(gsArmCheckBytes) - 1 ? dst1 - dst0 + 1 : 0;
	uint32_t i;
	for (i = 0; i < len; ++i) {
		gsArmCheckBytes[i] = cpu->memory.load8(cpu, dst0 + i, NULL);
	}
	// Back to the state between instructions it started from (same region).
	*cpu = gsArmCheckIn;
	unsigned steps = 0;
	while (cpu->cycles < gsArmCheckNat.cycles && steps < 2000000) {
		gsArmStep1(cpu);
		++steps;
	}
	++gsArmChecks;
	char d[600];
	int n = 0;
	for (i = 0; i < 16; ++i) {
		if (cpu->gprs[i] != gsArmCheckNat.gprs[i] && n < (int) sizeof(d) - 40) {
			n += snprintf(d + n, sizeof(d) - n, " r%u %08X/%08X", (unsigned) i, (unsigned) gsArmCheckNat.gprs[i], (unsigned) cpu->gprs[i]);
		}
	}
	if (cpu->cpsr.packed != gsArmCheckNat.cpsr.packed) {
		n += snprintf(d + n, sizeof(d) - n, " cpsr %08X/%08X", (unsigned) gsArmCheckNat.cpsr.packed, (unsigned) cpu->cpsr.packed);
	}
	if (cpu->cycles != gsArmCheckNat.cycles) {
		n += snprintf(d + n, sizeof(d) - n, " cyc %d/%d", (int) (gsArmCheckNat.cycles - gsArmCheckIn.cycles), (int) (cpu->cycles - gsArmCheckIn.cycles));
	}
	if (cpu->prefetch[0] != gsArmCheckNat.prefetch[0] || cpu->prefetch[1] != gsArmCheckNat.prefetch[1]) {
		n += snprintf(d + n, sizeof(d) - n, " pf %08X,%08X/%08X,%08X", (unsigned) gsArmCheckNat.prefetch[0], (unsigned) gsArmCheckNat.prefetch[1],
		              (unsigned) cpu->prefetch[0], (unsigned) cpu->prefetch[1]);
	}
	for (i = 0; i < len; ++i) {
		if (cpu->memory.load8(cpu, dst0 + i, NULL) != gsArmCheckBytes[i]) {
			n += snprintf(d + n, sizeof(d) - n, " byte+%u", (unsigned) i);
			break;
		}
	}
	if (n && gsArmCheckBad++ < 40) {
		FILE* f = fopen("sdmc:/3ds/mgba/armcheck.log", "a");
		if (f) {
			fprintf(f, "#%u %08X from %08X steps %u bytes %u; native/interp:%s\n", gsArmChecks, (unsigned) base, (unsigned) pc, steps, (unsigned) len, d);
			fclose(f);
		}
	}
	return true;
}
#endif

#ifdef GS_PERF_LOG
// At each game load (gsHooksSetGame): a file open mid-game was a 20 ms frame.
void gsArmCheckRead(void) {
	FILE* on = fopen("sdmc:/3ds/mgba/armcheck.on", "r");
	gsArmCheckOn = on != NULL;
	if (on) {
		gsArmCheckOn = fgetc(on) == '2' ? 2 : 1;
		fclose(on);
	}
}
#endif

bool gsTryGs2DecompJump(struct ARMCore* cpu) {
	struct GBA* gba = (struct GBA*) cpu->master;
	uint32_t armPc = cpu->gprs[ARM_PC];
	uint32_t pc = armPc - WORD_SIZE_ARM;
	const struct GsArmGen* g = NULL;
	uint32_t base = 0;
	if (armPc == gsGs2Fmt2ResumePc && gsArmGenResumeGen == gsIwramWriteGen) {
		g = gsArmGenResume;
		base = gsArmGenResumeBase;
	}
	gsGs2Fmt2ResumePc = 0;
#ifdef GS_PERF_LOG
	// natmask / actab gate 27 off: the interpreter's (the A/B).
	extern uint32_t gsNatMask;
	if (!((gsNatMask >> 27) & 1)) {
		return false;
	}
#endif
	if (!gsHleDecompEnabled || gba->memory.activeRegion != GBA_REGION_IWRAM) {
		return false;
	}
	if (!g) {
		size_t k;
		int e;
		uint16_t hint = gsHint16(cpu->prefetch[0]);
		for (k = 0; k < GS_ARMGENS && !g; ++k) {
			const struct GsArmGen* c = &gsArmGens[k];
			for (e = 0; e < 3 && c->entry[e]; ++e) {
				if (c->hint[e] != hint) {
					continue;
				}
				uint32_t at = pc - c->entry[e];
				if (at - GBA_BASE_IWRAM > GBA_SIZE_IWRAM - c->words * 4 || (at & 3)) {
					continue;
				}
				const uint8_t* code = (const uint8_t*) gba->memory.iwram + (at & (GBA_SIZE_IWRAM - 1));
				uint32_t first;
				LOAD_32(first, 0, code);
				if (gsHint16(first) != c->hint0) {
					continue;
				}
				if (!(gsArmGenOkBase[k] == at && gsArmGenOkGen[k] == gsIwramWriteGen)) {
					if (gsSig32(code, c->words) != c->sig) {
						continue;
					}
					gsArmGenOkBase[k] = at;
					gsArmGenOkGen[k] = gsIwramWriteGen;
				}
				g = c;
				base = at;
				break;
			}
		}
		if (!g) {
			return false;
		}
	}
	bool ran;
#ifdef GS_PERF_LOG
	ran = gsArmCheckOn ? _armChecked(cpu, g, pc, base) : g->run(cpu, pc, base);
#else
	ran = g->run(cpu, pc, base);
#endif
	if (!ran) {
		return false;
	}
	++gsGs2Fmt2Runs;
	if (cpu->gprs[ARM_PC] - WORD_SIZE_ARM - base < g->words * 4u) {
		gsGs2Fmt2ResumePc = cpu->gprs[ARM_PC];
		gsArmGenResumeGen = gsIwramWriteGen;
		gsArmGenResume = g;
		gsArmGenResumeBase = base;
	}
	return true;
}
