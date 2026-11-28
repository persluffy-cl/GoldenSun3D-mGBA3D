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
