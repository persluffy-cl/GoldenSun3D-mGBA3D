/* Shared helpers for the native paths that replace interpreted IWRAM ARM
 * loops instruction-for-instruction (gs_blend.c, gs_mixout.c): the
 * interpreter's registers, flags, memory accesses and exact cycle counts
 * (isa-arm.c with the GBAFast* handlers, code running from IWRAM so there
 * is no prefetch stall). Data accesses must be EWRAM/IWRAM (gsnRam).
 */
#ifndef GS_NATIVE_H
#define GS_NATIVE_H

#include <mgba/internal/arm/isa-inlines.h>
#include <mgba/internal/gba/gba.h>
#include <mgba/internal/gba/memory.h>

struct GsNative {
	struct GBAMemory* mem;
	uint32_t* r;
	bool n, z, c, v;
	int32_t cycles;
	// Instruction costs: prefetch, extra for a taken branch, N-S for loads/stores.
	int32_t p, branch, ns;
	int32_t ew16, ew32;
};

// Plain memory handlers and code in IWRAM, as the cycle counts assume.
static inline bool gsnUsable(struct ARMCore* cpu, struct GBA* gba) {
	return cpu->memory.load8 == GBALoad8 && cpu->memory.store8 == GBAStore8 && cpu->memory.load32 == GBALoad32 &&
	       cpu->memory.store32 == GBAStore32 && cpu->memory.loadMultiple == GBALoadMultiple &&
	       cpu->memory.storeMultiple == GBAStoreMultiple && gba->memory.activeRegion == GBA_REGION_IWRAM;
}

static inline void gsnBegin(struct GsNative* b, struct ARMCore* cpu, struct GBA* gba) {
	b->mem = &gba->memory;
	b->r = (uint32_t*) cpu->gprs;
	b->n = cpu->cpsr.n;
	b->z = cpu->cpsr.z;
	b->c = cpu->cpsr.c;
	b->v = cpu->cpsr.v;
	b->cycles = cpu->cycles;
	b->p = 1 + cpu->memory.activeSeqCycles32;
	b->branch = 2 + cpu->memory.activeNonseqCycles32 + cpu->memory.activeSeqCycles32;
	b->ns = cpu->memory.activeNonseqCycles32 - cpu->memory.activeSeqCycles32;
	b->ew16 = gba->memory.waitstatesNonseq16[GBA_REGION_EWRAM];
	b->ew32 = gba->memory.waitstatesNonseq32[GBA_REGION_EWRAM];
}

// Writes the state back and refills the pipeline at `pc` as the
// interpreter's own branch or fall-through would (cycles already counted).
static inline void gsnEnd(struct GsNative* b, struct ARMCore* cpu, uint32_t pc) {
	cpu->cpsr.n = b->n;
	cpu->cpsr.z = b->z;
	cpu->cpsr.c = b->c;
	cpu->cpsr.v = b->v;
	cpu->cycles = b->cycles;
	cpu->gprs[ARM_PC] = pc;
	ARMWritePC(cpu);
}

static inline bool gsnRam(uint32_t address) {
	return ((address >> BASE_OFFSET) - GBA_REGION_EWRAM) <= 1;
}

static inline bool gsnIwram(uint32_t address) {
	return (address >> BASE_OFFSET) == GBA_REGION_IWRAM;
}

static inline uint8_t* gsnByte(struct GsNative* b, uint32_t address) {
	if (gsnIwram(address)) {
		return (uint8_t*) b->mem->iwram + (address & (GBA_SIZE_IWRAM - 1));
	}
	return (uint8_t*) b->mem->wram + (address & (GBA_SIZE_EWRAM - 1));
}

// ldrb / strb / ldr / str: prefetch + N-S + the GBAFast* wait.
static inline uint32_t gsnLoad8(struct GsNative* b, uint32_t address) {
	b->cycles += b->p + b->ns + 2 + (gsnIwram(address) ? 0 : b->ew16);
	return *gsnByte(b, address);
}

// Stores to IWRAM count as IWRAM writes for gsIwramWriteGen (gba/memory.c).
static inline void gsnStore8(struct GsNative* b, uint32_t address, uint32_t value) {
	if (gsnIwram(address)) {
		b->cycles += b->p + b->ns + 1;
		++gsIwramWriteGen;
	} else {
		b->cycles += b->p + b->ns + 1 + b->ew16;
	}
	*gsnByte(b, address) = value;
}

static inline uint32_t gsnLoad32(struct GsNative* b, uint32_t address) {
	b->cycles += b->p + b->ns + 2 + (gsnIwram(address) ? 0 : b->ew32);
	uint32_t value;
	if (gsnIwram(address)) {
		LOAD_32(value, address & (GBA_SIZE_IWRAM - 4), b->mem->iwram);
	} else {
		LOAD_32(value, address & (GBA_SIZE_EWRAM - 4), b->mem->wram);
	}
	int rotate = (address & 3) << 3;
	return ROR(value, rotate);
}

static inline void gsnStore32(struct GsNative* b, uint32_t address, uint32_t value) {
	b->cycles += b->p + b->ns + 1 + (gsnIwram(address) ? 0 : b->ew32);
	if (gsnIwram(address)) {
		++gsIwramWriteGen;
		STORE_32(value, address & (GBA_SIZE_IWRAM - 4), b->mem->iwram);
	} else {
		STORE_32(value, address & (GBA_SIZE_EWRAM - 4), b->mem->wram);
	}
}

// Byte reads that may also come from cartridge ROM (sample data): RAM, or
// in-bounds ROM0-ROM2_EX (GBAFastLoad8's ROM path: region wait + 2).
static inline bool gsnReadable8(struct GsNative* b, uint32_t address) {
	uint32_t region = address >> BASE_OFFSET;
	return gsnRam(address) || (region >= GBA_REGION_ROM0 && region <= GBA_REGION_ROM2_EX &&
	                           (address & (GBA_SIZE_ROM0 - 1)) < b->mem->romSize);
}

static inline uint32_t gsnLoad8Any(struct GsNative* b, uint32_t address) {
	if (gsnRam(address)) {
		return gsnLoad8(b, address);
	}
	b->cycles += b->p + b->ns + 2 + b->mem->waitstatesNonseq16[address >> BASE_OFFSET];
	return ((uint8_t*) b->mem->rom)[address & (GBA_SIZE_ROM0 - 1)];
}

static inline int32_t gsnLoad8Wait(struct GsNative* b, uint32_t address) {
	if (gsnRam(address)) {
		return 2 + (gsnIwram(address) ? 0 : b->ew16);
	}
	return 2 + b->mem->waitstatesNonseq16[address >> BASE_OFFSET];
}

// ldmia / stmia of `count` consecutive registers from `first`, no
// writeback handled here (GBAFastLoadMultiple / GBAFastStoreMultiple waits;
// the address must be word aligned).
static inline void gsnLoadMultiple(struct GsNative* b, uint32_t address, int first, int count) {
	int region = address >> BASE_OFFSET;
	int32_t wait = b->mem->waitstatesSeq32[region] - b->mem->waitstatesNonseq32[region] + 1;
	int i;
	for (i = 0; i < count; ++i) {
		uint32_t a = address + i * 4;
		if (region == GBA_REGION_IWRAM) {
			LOAD_32(b->r[first + i], a & (GBA_SIZE_IWRAM - 4), b->mem->iwram);
			wait += 1;
		} else {
			LOAD_32(b->r[first + i], a & (GBA_SIZE_EWRAM - 4), b->mem->wram);
			wait += b->mem->waitstatesSeq32[GBA_REGION_EWRAM] + 1;
		}
	}
	b->cycles += b->p + b->ns + wait;
}

static inline void gsnStoreMultiple(struct GsNative* b, uint32_t address, int first, int count) {
	int region = address >> BASE_OFFSET;
	int32_t wait = b->mem->waitstatesSeq32[region] - b->mem->waitstatesNonseq32[region];
	if (region == GBA_REGION_IWRAM) {
		++gsIwramWriteGen;
	}
	int i;
	for (i = 0; i < count; ++i) {
		uint32_t a = address + i * 4;
		if (region == GBA_REGION_IWRAM) {
			STORE_32(b->r[first + i], a & (GBA_SIZE_IWRAM - 4), b->mem->iwram);
			wait += 1;
		} else {
			STORE_32(b->r[first + i], a & (GBA_SIZE_EWRAM - 4), b->mem->wram);
			wait += b->mem->waitstatesSeq32[GBA_REGION_EWRAM] + 1;
		}
	}
	b->cycles += b->p + b->ns + wait;
}

// ldm / stm of a register list (`mask`, ascending from `address`, so the
// lowest address of the block; no writeback), same waits as above.
static inline void gsnLoadMask(struct GsNative* b, uint32_t address, unsigned mask) {
	int region = address >> BASE_OFFSET;
	int32_t wait = b->mem->waitstatesSeq32[region] - b->mem->waitstatesNonseq32[region] + 1;
	int i;
	for (i = 0; mask; ++i, mask >>= 1) {
		if (!(mask & 1)) {
			continue;
		}
		if (region == GBA_REGION_IWRAM) {
			LOAD_32(b->r[i], address & (GBA_SIZE_IWRAM - 4), b->mem->iwram);
			wait += 1;
		} else {
			LOAD_32(b->r[i], address & (GBA_SIZE_EWRAM - 4), b->mem->wram);
			wait += b->mem->waitstatesSeq32[GBA_REGION_EWRAM] + 1;
		}
		address += 4;
	}
	b->cycles += b->p + b->ns + wait;
}

static inline void gsnStoreMask(struct GsNative* b, uint32_t address, unsigned mask) {
	int region = address >> BASE_OFFSET;
	int32_t wait = b->mem->waitstatesSeq32[region] - b->mem->waitstatesNonseq32[region];
	if (region == GBA_REGION_IWRAM) {
		++gsIwramWriteGen;
	}
	int i;
	for (i = 0; mask; ++i, mask >>= 1) {
		if (!(mask & 1)) {
			continue;
		}
		if (region == GBA_REGION_IWRAM) {
			STORE_32(b->r[i], address & (GBA_SIZE_IWRAM - 4), b->mem->iwram);
			wait += 1;
		} else {
			STORE_32(b->r[i], address & (GBA_SIZE_EWRAM - 4), b->mem->wram);
			wait += b->mem->waitstatesSeq32[GBA_REGION_EWRAM] + 1;
		}
		address += 4;
	}
	b->cycles += b->p + b->ns + wait;
}

// The signed multiplier wait on rs (ARM_WAIT_SMUL).
static inline int32_t gsnMulWait(uint32_t s) {
	if ((s & 0xFFFFFF00) == 0xFFFFFF00 || !(s & 0xFFFFFF00)) {
		return 1;
	} else if ((s & 0xFFFF0000) == 0xFFFF0000 || !(s & 0xFFFF0000)) {
		return 2;
	} else if ((s & 0xFF000000) == 0xFF000000 || !(s & 0xFF000000)) {
		return 3;
	}
	return 4;
}

// mul: prefetch + the multiplier wait on rs + N-S.
static inline uint32_t gsnMul(struct GsNative* b, uint32_t m, uint32_t s) {
	b->cycles += b->p + gsnMulWait(s) + b->ns;
	return m * s;
}

// mla: one more cycle than mul.
static inline uint32_t gsnMla(struct GsNative* b, uint32_t m, uint32_t s, uint32_t acc) {
	b->cycles += b->p + 1 + gsnMulWait(s) + b->ns;
	return m * s + acc;
}

// smull / smlal (isa-arm.c SMULL / SMLAL): the multiplier wait on rs plus
// one cycle, two for the accumulate.
static inline void gsnSmull(struct GsNative* b, int rdLo, int rdHi, uint32_t m, uint32_t s) {
	b->cycles += b->p + 1 + gsnMulWait(s) + b->ns;
	int64_t d = ((int64_t) (int32_t) m) * ((int64_t) (int32_t) s);
	b->r[rdLo] = d;
	b->r[rdHi] = d >> 32;
}

static inline void gsnSmlal(struct GsNative* b, int rdLo, int rdHi, uint32_t m, uint32_t s) {
	b->cycles += b->p + 2 + gsnMulWait(s) + b->ns;
	int64_t d = ((int64_t) (int32_t) m) * ((int64_t) (int32_t) s) + b->r[rdLo];
	int32_t dHi = b->r[rdHi] + (d >> 32);
	b->r[rdLo] = d;
	b->r[rdHi] = dHi;
}

// Flags of cmp/subs m - n and adds m + n.
static inline uint32_t gsnSubs(struct GsNative* b, uint32_t m, uint32_t n) {
	uint32_t d = m - n;
	b->n = d >> 31;
	b->z = !d;
	b->c = m >= n;
	b->v = ((m ^ n) & (m ^ d)) >> 31;
	return d;
}

static inline uint32_t gsnAdds(struct GsNative* b, uint32_t m, uint32_t n) {
	uint32_t d = m + n;
	b->n = d >> 31;
	b->z = !d;
	b->c = d < m;
	b->v = (~(m ^ n) & (m ^ d)) >> 31;
	return d;
}

static inline bool gsnGt(struct GsNative* b) {
	return !b->z && b->n == b->v;
}

// A conditional branch: taken also costs the refill.
static inline void gsnBranch(struct GsNative* b, bool taken) {
	b->cycles += b->p + (taken ? b->branch : 0);
}

#endif
