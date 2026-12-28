/* What the block natives (tools/gs3d/gen_fx.py) run on; included by the
 * generated file, after its timing tables. */
struct FxMem {
	uint8_t* ew;
	uint8_t* iw;
	const uint8_t* rom;
	uint32_t romSize;
};

// GBAMemoryStall's outcome from how far the prefetch buffer is ahead.
#define FX_STALL(T, PC4) \
	uint32_t d = *last - (PC4); \
	const uint8_t* e = (T)[d < 16 ? d >> 1 : 0]; \
	*cyc += e[0]; \
	*last = (PC4) + e[1]

// A load / store of `size` bytes by the instruction at pc4 - 4 (from the
// unit's base, as `last`), at the interpreter's timing; false, with nothing
// done, outside EWRAM / IWRAM (and the cartridge, for loads) or misaligned.
static inline __attribute__((always_inline)) bool _fxLoad(const struct FxMem* x, uint32_t a, const int size, const uint32_t pc4,
                                                          int32_t* cyc, uint32_t* last, uint32_t* v) {
	const uint8_t* m;
	const uint8_t (*t)[2];
	uint32_t region = a >> 24;
	if (size > 1 && (a & (size - 1))) {
		return false;
	}
	if (region == 3) {
		m = &x->iw[a & 0x7FFF];
		t = _fxTIwL;
	} else if (region == 2) {
		m = &x->ew[a & 0x3FFFF];
		t = size == 4 ? _fxTE32L : _fxTE16L;
	} else if ((region & ~1u) == 8 && (a & 0x1FFFFFF) < x->romSize) {
		m = &x->rom[a & 0x1FFFFFF];
		*v = size == 4 ? *(const uint32_t*) m : size == 2 ? *(const uint16_t*) m : *m;
		*cyc += size == 4 ? FX_ROM32 : FX_ROM16;
		return true;
	} else {
		return false;
	}
	*v = size == 4 ? *(const uint32_t*) m : size == 2 ? *(const uint16_t*) m : *m;
	FX_STALL(t, pc4);
	return true;
}

static inline __attribute__((always_inline)) bool _fxStore(const struct FxMem* x, uint32_t a, uint32_t v, const int size,
                                                           const uint32_t pc4, int32_t* cyc, uint32_t* last) {
	uint8_t* m;
	const uint8_t (*t)[2];
	uint32_t region = a >> 24;
	if (size > 1 && (a & (size - 1))) {
		return false;
	}
	if (region == 2) {
		m = &x->ew[a & 0x3FFFF];
		t = size == 4 ? _fxTE32S : _fxTE16S;
	} else if (region == 3) {
		m = &x->iw[a & 0x7FFF];
		t = _fxTIwS;
	} else {
		return false;
	}
	if (size == 4) {
		*(uint32_t*) m = v;
	} else if (size == 2) {
		*(uint16_t*) m = v;
	} else {
		*m = v;
	}
	FX_STALL(t, pc4);
	return true;
}

// muls: the multiplier's wait on the old rd, through the stall.
static inline __attribute__((always_inline)) void _fxMulWait(uint32_t rs, const uint32_t pc4, int32_t* cyc, uint32_t* last) {
	uint32_t m = rs ^ (uint32_t) ((int32_t) rs >> 31);
	const uint8_t (*t)[2] = !(m >> 8) ? _fxTMul1 : !(m >> 16) ? _fxTMul2 : !(m >> 24) ? _fxTMul3 : _fxTMul4;
	FX_STALL(t, pc4);
}

static inline uint32_t _fxLsl(uint32_t d, uint32_t rs, uint32_t* c) {
	rs &= 0xFF;
	if (!rs) {
		return d;
	}
	if (rs < 32) {
		*c = (d >> (32 - rs)) & 1;
		return d << rs;
	}
	*c = rs > 32 ? 0 : d & 1;
	return 0;
}

static inline uint32_t _fxLsr(uint32_t d, uint32_t rs, uint32_t* c) {
	rs &= 0xFF;
	if (!rs) {
		return d;
	}
	if (rs < 32) {
		*c = (d >> (rs - 1)) & 1;
		return d >> rs;
	}
	*c = rs > 32 ? 0 : d >> 31;
	return 0;
}

static inline uint32_t _fxAsr(uint32_t d, uint32_t rs, uint32_t* c) {
	rs &= 0xFF;
	if (!rs) {
		return d;
	}
	if (rs < 32) {
		*c = (d >> (rs - 1)) & 1;
		return (uint32_t) ((int32_t) d >> rs);
	}
	*c = d >> 31;
	return (uint32_t) ((int32_t) d >> 31);
}

static inline uint32_t _fxRor(uint32_t d, uint32_t rs, uint32_t* c) {
	rs &= 0xFF;
	if (!rs) {
		return d;
	}
	rs &= 31;
	if (!rs) {
		*c = d >> 31;
		return d;
	}
	*c = (d >> (rs - 1)) & 1;
	return (d >> rs) | (d << (32 - rs));
}

// The state in locals: registers, cycles, flags (nz: a value with the
// result's N and Z; vx: V in bit 31), the prefetch buffer's end and the last
// branch target as offsets from the unit's base.
#define FX_BEGIN \
	struct GBA* gba = (struct GBA*) cpu->master; \
	const struct FxMem x = { (uint8_t*) gba->memory.wram, (uint8_t*) gba->memory.iwram, (const uint8_t*) gba->memory.rom, \
		                     gba->memory.romSize }; \
	const uint8_t* const lit = &x.rom[base & 0x1FFFFFF]; \
	uint32_t po = (uint32_t) cpu->gprs[ARM_PC] - WORD_SIZE_THUMB - base; \
	uint32_t r0 = cpu->gprs[0], r1 = cpu->gprs[1], r2 = cpu->gprs[2], r3 = cpu->gprs[3], r4 = cpu->gprs[4], r5 = cpu->gprs[5], \
	         r6 = cpu->gprs[6], r7 = cpu->gprs[7], r8 = cpu->gprs[8], r9 = cpu->gprs[9], r10 = cpu->gprs[10], \
	         r11 = cpu->gprs[11], r12 = cpu->gprs[12], r13 = cpu->gprs[13], r14 = cpu->gprs[14]; \
	int32_t cyc = cpu->cycles; \
	const int32_t start = cyc; \
	const int32_t ne = cpu->nextEvent; \
	uint32_t nz = cpu->cpsr.z ? 0 : cpu->cpsr.n ? 0x80000000u : 1; \
	uint32_t c = cpu->cpsr.c; \
	uint32_t vx = (uint32_t) cpu->cpsr.v << 31; \
	uint32_t last = gba->memory.lastPrefetchedPc ? gba->memory.lastPrefetchedPc - base : FX_NOLAST; \
	uint32_t jump = ~0u; \
	uint32_t v = 0; \
	bool taken = false; \
	(void) lit; \
	(void) v;
#define FX_LIT(O) (*(const uint32_t*) &lit[O])

#define FX_END \
out: \
	if (cyc == start) { \
		return false; \
	} \
	cpu->gprs[0] = r0; \
	cpu->gprs[1] = r1; \
	cpu->gprs[2] = r2; \
	cpu->gprs[3] = r3; \
	cpu->gprs[4] = r4; \
	cpu->gprs[5] = r5; \
	cpu->gprs[6] = r6; \
	cpu->gprs[7] = r7; \
	cpu->gprs[8] = r8; \
	cpu->gprs[9] = r9; \
	cpu->gprs[10] = r10; \
	cpu->gprs[11] = r11; \
	cpu->gprs[12] = r12; \
	cpu->gprs[13] = r13; \
	cpu->gprs[14] = r14; \
	_fxOut(cpu, base, po, cyc, (int32_t) nz < 0 ? 8 : !nz ? 4 : 0, (c << 1) | (vx >> 31) | ((uint32_t) taken << 4), last, jump); \
	return true;

// The end of a run, as the interpreter's own steps leave it (_nerCommit).
static __attribute__((noinline)) void _fxOut(struct ARMCore* cpu, uint32_t base, uint32_t po, int32_t cyc, uint32_t nz,
                                             uint32_t cvt, uint32_t last, uint32_t jump) {
	struct GBA* gba = (struct GBA*) cpu->master;
	uint32_t pc = base + po;
	cpu->cpsr.n = nz >> 3;
	cpu->cpsr.z = (nz >> 2) & 1;
	cpu->cpsr.c = (cvt >> 1) & 1;
	cpu->cpsr.v = cvt & 1;
	cpu->cycles = cyc;
	if (cvt >> 4) {
		cpu->gprs[ARM_PC] = pc;
		ThumbWritePC(cpu);
		return;
	}
	gba->memory.lastPrefetchedPc = last == FX_NOLAST ? 0 : base + last;
	if (jump != ~0u) {
		gba->lastJump = base + jump;
	}
	LOAD_16(cpu->prefetch[0], pc & cpu->memory.activeMask, cpu->memory.activeRegion);
	LOAD_16(cpu->prefetch[1], (pc + WORD_SIZE_THUMB) & cpu->memory.activeMask, cpu->memory.activeRegion);
	cpu->gprs[ARM_PC] = pc + WORD_SIZE_THUMB;
}

struct GsFxUnit {
	bool (*run)(struct ARMCore* cpu, uint32_t base);
	uint32_t sig;
	uint16_t size, ranges, marks, bases;
	const uint16_t (*range)[2]; // offset, instructions
	const uint16_t* mark;
	const uint32_t* base;
};
#define FX_N(A) (sizeof(A) / sizeof(*(A)))
