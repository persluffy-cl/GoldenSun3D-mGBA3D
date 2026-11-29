/* Helpers for the generated threaded natives (tools/gen_native.py), on top
 * of gs_particles.c's GsNer ones and GS_T macros: the remaining Thumb
 * instructions at the interpreter's own timing (arm/isa-thumb.c, the
 * GBAFast* loads / stores and GBAMemoryStall). Included by gs_particles.c
 * after the GS_T macros. */

// lsr #32 / asr #32 (immediate 0).
static inline uint32_t _gLsr32(struct GsNer* s, uint32_t m) {
	s->c = m >> 31;
	return _nNz(s, 0);
}

static inline uint32_t _gAsr32(struct GsNer* s, uint32_t m) {
	s->c = m >> 31;
	return _nNz(s, s->c ? 0xFFFFFFFFu : 0);
}

// Shifts by a register (LSL2 / LSR2 / ASR2 / ROR): one internal cycle more.
static inline uint32_t _gLslR(struct GsNer* s, uint32_t d, uint32_t rs) {
	rs &= 0xFF;
	if (rs) {
		if (rs < 32) {
			s->c = (d >> (32 - rs)) & 1;
			d <<= rs;
		} else {
			s->c = rs > 32 ? 0 : d & 1;
			d = 0;
		}
	}
	++s->cycles;
	return _nNz(s, d);
}

static inline uint32_t _gLsrR(struct GsNer* s, uint32_t d, uint32_t rs) {
	rs &= 0xFF;
	if (rs) {
		if (rs < 32) {
			s->c = (d >> (rs - 1)) & 1;
			d >>= rs;
		} else {
			s->c = rs > 32 ? 0 : d >> 31;
			d = 0;
		}
	}
	++s->cycles;
	return _nNz(s, d);
}

static inline uint32_t _gAsrR(struct GsNer* s, uint32_t d, uint32_t rs) {
	rs &= 0xFF;
	if (rs) {
		if (rs < 32) {
			s->c = (d >> (rs - 1)) & 1;
			d = (uint32_t) ((int32_t) d >> rs);
		} else {
			s->c = d >> 31;
			d = s->c ? 0xFFFFFFFFu : 0;
		}
	}
	++s->cycles;
	return _nNz(s, d);
}

static inline uint32_t _gRorR(struct GsNer* s, uint32_t d, uint32_t rs) {
	rs &= 0xFF;
	if (rs) {
		uint32_t r4 = rs & 0x1F;
		if (r4) {
			s->c = (d >> (r4 - 1)) & 1;
			d = (d >> r4) | (d << (32 - r4));
		} else {
			s->c = d >> 31;
		}
	}
	++s->cycles;
	return _nNz(s, d);
}

// adc / sbc (THUMB_ADDITION_S / THUMB_SUBTRACTION_CARRY_S on the old carry).
static inline uint32_t _gAdc(struct GsNer* s, uint32_t d, uint32_t n) {
	uint32_t r = d + n + s->c;
	s->n = r >> 31;
	s->z = !r;
	s->c = (d >> 31) + (n >> 31) > (r >> 31);
	s->v = (~(d ^ n) & (d ^ r)) >> 31;
	_nAlu(s);
	return r;
}

static inline uint32_t _gSbc(struct GsNer* s, uint32_t d, uint32_t n) {
	uint32_t borrow = !s->c;
	uint32_t r = d - n - borrow;
	s->n = r >> 31;
	s->z = !r;
	s->c = (uint64_t) d >= (uint64_t) n + borrow;
	s->v = ((d ^ n) & (d ^ r)) >> 31;
	_nAlu(s);
	return r;
}

// mul rd, rn: the multiplier wait on rd's old value through the prefetch
// stall, then N16 - S16 (isa-thumb.c MUL).
static inline uint32_t _gMul(struct GsNer* s, uint32_t d, uint32_t n, uint32_t insn) {
	s->cycles += s->p + _stall(s->cpu, s->mem, insn + 4, _nMulWait(d), &s->last) + s->ns;
	d *= n;
	s->n = d >> 31;
	s->z = !d;
	return d;
}

// A ROM literal folded at generation time (its word is in the code hash):
// GBALoad32's cartridge cost, no stall.
static inline void _gRomCost32(struct GsNer* s, uint32_t region) {
	s->cycles += s->p + s->ns + s->mem->waitstatesNonseq32[region] + 2;
}

// ldrh / ldrsh / ldrsb from RAM (through the stall) or in-bounds ROM.
static inline uint32_t _gLoad16Any(struct GsNer* s, uint32_t address, uint32_t insn) {
	uint32_t region = address >> BASE_OFFSET;
	if (region >= GBA_REGION_ROM0 && region <= GBA_REGION_ROM2_EX) {
		return _nRom16(s, address);
	}
	return _nLoad16(s, address, insn);
}

static inline uint32_t _gLoad16sAny(struct GsNer* s, uint32_t address, uint32_t insn) {
	uint32_t region = address >> BASE_OFFSET;
	if (region >= GBA_REGION_ROM0 && region <= GBA_REGION_ROM2_EX) {
		return (uint32_t) (int32_t) (int16_t) _nRom16(s, address);
	}
	return _nLoad16s(s, address, insn);
}

static inline uint32_t _gLoad8sAny(struct GsNer* s, uint32_t address, uint32_t insn) {
	return (uint32_t) (int32_t) (int8_t) _nLoad8Any(s, address, insn);
}

// GBAFastLoadMultiple / GBAFastStoreMultiple on RAM for `n` words at
// `address` (as _nPop / _nPush), false (nothing done) elsewhere.
static inline bool _gMultiRam(uint32_t address) {
	return ((address >> BASE_OFFSET) - GBA_REGION_EWRAM) <= 1 && !(address & 3);
}

static inline int32_t _gLoadMultiWait(struct GsNer* s, uint32_t address, int n) {
	int32_t wait;
	if ((address >> BASE_OFFSET) == GBA_REGION_IWRAM) {
		wait = s->mem->waitstatesSeq32[GBA_REGION_IWRAM] - s->mem->waitstatesNonseq32[GBA_REGION_IWRAM] + n;
	} else {
		int seq = s->mem->waitstatesSeq32[GBA_REGION_EWRAM];
		wait = seq - s->mem->waitstatesNonseq32[GBA_REGION_EWRAM] + n * (seq + 1);
	}
	return wait + 1;
}

static inline int32_t _gStoreMultiWait(struct GsNer* s, uint32_t address, int n) {
	uint32_t region = address >> BASE_OFFSET;
	int seq = region == GBA_REGION_IWRAM ? 0 : s->mem->waitstatesSeq32[GBA_REGION_EWRAM];
	return s->mem->waitstatesSeq32[region] - s->mem->waitstatesNonseq32[region] + n * (seq + 1);
}

// push {mask} (no undo record, so up to 9 registers).
static inline bool _gPush(struct GsNer* s, uint32_t mask, uint32_t insn) {
	int n = __builtin_popcount(mask);
	uint32_t address = s->r[ARM_SP] - 4 * n;
	if (!_gMultiRam(address)) {
		return false;
	}
	s->cycles += s->p + s->ns + _stall(s->cpu, s->mem, insn + 4, _gStoreMultiWait(s, address, n), &s->last);
	uint32_t a = address;
	int i;
	for (i = 0; i < 16; ++i) {
		if (mask & (1u << i)) {
			STORE_32(s->r[i], 0, _nRam(s, a));
			a += 4;
		}
	}
	s->r[ARM_SP] = address;
	return true;
}

// stmia rb!, {mask}: the values before the write-back (GBAStoreMultiple).
static inline bool _gStm(struct GsNer* s, int rb, uint32_t mask, uint32_t insn) {
	int n = __builtin_popcount(mask);
	uint32_t address = s->r[rb];
	if (!_gMultiRam(address)) {
		return false;
	}
	s->cycles += s->p + s->ns + _stall(s->cpu, s->mem, insn + 4, _gStoreMultiWait(s, address, n), &s->last);
	uint32_t a = address;
	int i;
	for (i = 0; i < 16; ++i) {
		if (mask & (1u << i)) {
			STORE_32(s->r[i], 0, _nRam(s, a));
			a += 4;
		}
	}
	s->r[rb] = a;
	return true;
}

// ldmia rb!, {mask}: no write-back when rb is loaded.
static inline bool _gLdm(struct GsNer* s, int rb, uint32_t mask, uint32_t insn) {
	int n = __builtin_popcount(mask);
	uint32_t address = s->r[rb];
	if (!_gMultiRam(address)) {
		return false;
	}
	s->cycles += s->p + s->ns + _stall(s->cpu, s->mem, insn + 4, _gLoadMultiWait(s, address, n), &s->last);
	uint32_t a = address;
	int i;
	for (i = 0; i < 16; ++i) {
		if (mask & (1u << i)) {
			LOAD_32(s->r[i], 0, _nRam(s, a));
			a += 4;
		}
	}
	if (!(mask & (1u << rb))) {
		s->r[rb] = a;
	}
	return true;
}

// Whether ThumbWritePC can go to `target` here: IWRAM, EWRAM or the ROM.
static inline bool _gJumpOk(const struct GsNer* s, uint32_t target) {
	uint32_t region = target >> BASE_OFFSET;
	if (region - GBA_REGION_EWRAM <= 1) {
		return true;
	}
	return region >= GBA_REGION_ROM0 && region <= GBA_REGION_ROM2_EX &&
	    (target & (GBA_SIZE_ROM0 - 2)) < s->mem->romSize;
}

// ThumbWritePC to `target` (bit 0 ignored) after `pre` cycles (the
// instruction's own, at the old region's timing): the region switch then
// and there and the refill at the new region's timing. False (nothing done)
// for a target _gJumpOk refuses.
static inline bool _gJump(struct GsNer* s, uint32_t target, int32_t pre) {
	if (!_gJumpOk(s, target)) {
		return false;
	}
	s->cycles += pre;
	if ((target >> BASE_OFFSET) != (uint32_t) s->mem->activeRegion) {
		s->cpu->memory.setActiveRegion(s->cpu, target & ~1u);
		_nRegionCosts(s);
	}
	s->cycles += s->branch;
	s->last = 0;
	return true;
}

// bx rm to Thumb code (bit 0 set); ARM targets are the interpreter's.
static inline bool _gBx(struct GsNer* s, uint32_t target) {
	return (target & 1) && _gJump(s, target, s->p);
}

// pop {mask, pc}: the PC word and its target checked first, so nothing is
// done when the interpreter has to take it.
static inline bool _gPopPc(struct GsNer* s, uint32_t mask, uint32_t insn) {
	int n = __builtin_popcount(mask) + 1;
	uint32_t address = s->r[ARM_SP];
	if (!_gMultiRam(address)) {
		return false;
	}
	uint32_t target;
	LOAD_32(target, 0, _nRam(s, address + 4 * (n - 1)));
	if (!_gJumpOk(s, target)) {
		return false;
	}
	// The stall against the popped PC, not insn + 4: GBA(Fast)LoadMultiple
	// has already written it to gprs[ARM_PC] when it calls GBAMemoryStall.
	// (Only differs with the prefetch buffer under 16 bytes ahead, e.g. after
	// a ROM str; the Lost Age's 0x08014148, 2 cycles, 2026-11-28 gencheck.)
	(void) insn;
	s->cycles += s->p + s->ns + _stall(s->cpu, s->mem, target, _gLoadMultiWait(s, address, n), &s->last);
	uint32_t a = address;
	int i;
	for (i = 0; i < 15; ++i) {
		if (mask & (1u << i)) {
			LOAD_32(s->r[i], 0, _nRam(s, a));
			a += 4;
		}
	}
	s->r[ARM_SP] = a + 4;
	s->r[ARM_PC] = target;
	_gJump(s, target, 0);
	return true;
}

#define GS_T_STORE8(ADDRESS, VALUE) \
	s.undo = 0; \
	_nStore8(&s, (ADDRESS), (VALUE), pc); \
	if (s.fail) { \
		goto out; \
	}
// A taken branch to the interpreter's code.
#define GS_T_BOUT(T) \
	_nBranch(&s, true); \
	GS_T_LEAVE(T)
// A conditional branch with both ways the interpreter's.
#define GS_T_BRXS(COND, T, N) \
	if (_nBranch(&s, (COND))) { \
		GS_T_LEAVE(T); \
	} \
	GS_T_STOP(N)

/* Compact natives (gen_native.py's default): the cycle counter, flags and
 * "last branch taken" live in the native's locals (cyc, N Z C V, taken), so
 * the compiler drops flag work nothing reads and sinks the rest into the
 * cold exits; memory accesses, stack operations and jumps are calls to the
 * shared noinline helpers below (s->cycles synced around them), each
 * returning the new cycle count (and a loaded value in the low half) or
 * GS_U_FAIL with nothing done. Every instruction has one cold exit, at its
 * own address, through _uOut. */
#define GS_U_FAIL INT32_MIN
#define GU_PACK(CYC, VALUE) (((uint64_t) (uint32_t) (CYC) << 32) | (uint32_t) (VALUE))
#define GU_FAILED(RV) ((int32_t) ((RV) >> 32) == GS_U_FAIL)
#define GU_CYC(RV) ((int32_t) ((RV) >> 32))
#define GU_NZCVT ((N << 3) | (Z << 2) | (C << 1) | V | ((uint32_t) taken << 4))

static __attribute__((noinline, cold)) bool _uOut(struct ARMCore* cpu, struct GsNer* s, uint32_t pc, int32_t cyc,
                                                   uint32_t nzcvt, uint32_t jump, int32_t start, unsigned* entries) {
	if (cyc == start) {
		return false; // nothing run (nothing changed either)
	}
	s->cycles = cyc;
	s->n = (nzcvt >> 3) & 1;
	s->z = (nzcvt >> 2) & 1;
	s->c = (nzcvt >> 1) & 1;
	s->v = nzcvt & 1;
	s->taken = (nzcvt >> 4) & 1;
	s->jump = jump;
	_nerCommit(cpu, s, pc);
	++*entries;
	return true;
}

#define GU_LOAD_FN(NAME, LOAD) \
	static __attribute__((noinline, unused)) uint64_t NAME(struct GsNer* s, uint32_t address, uint32_t insn, int32_t cyc) { \
		s->cycles = cyc; \
		s->fail = false; \
		uint32_t value = LOAD(s, address, insn); \
		return s->fail ? GU_PACK(GS_U_FAIL, 0) : GU_PACK(s->cycles, value); \
	}
GU_LOAD_FN(_uLd32, _nLoadAny32)
GU_LOAD_FN(_uLd16, _gLoad16Any)
GU_LOAD_FN(_uLd16s, _gLoad16sAny)
GU_LOAD_FN(_uLd8, _nLoad8Any)
GU_LOAD_FN(_uLd8s, _gLoad8sAny)

#define GU_STORE_FN(NAME, STORE) \
	static __attribute__((noinline, unused)) int32_t NAME(struct GsNer* s, uint32_t address, uint32_t value, uint32_t insn, \
	                                              int32_t cyc) { \
		s->cycles = cyc; \
		s->fail = false; \
		s->undo = 0; \
		STORE(s, address, value, insn); \
		return s->fail ? GS_U_FAIL : s->cycles; \
	}
GU_STORE_FN(_uSt32, _nStore32)
GU_STORE_FN(_uSt16, _nStore16)
GU_STORE_FN(_uSt8, _nStore8)

static __attribute__((noinline, unused)) int32_t _uPush(struct GsNer* s, uint32_t mask, uint32_t insn, int32_t cyc) {
	s->cycles = cyc;
	return _gPush(s, mask, insn) ? s->cycles : GS_U_FAIL;
}

static __attribute__((noinline, unused)) int32_t _uPop(struct GsNer* s, uint32_t mask, uint32_t insn, int32_t cyc) {
	s->cycles = cyc;
	s->fail = false;
	return _nPop(s, mask, insn) ? s->cycles : GS_U_FAIL;
}

static __attribute__((noinline, unused)) int32_t _uPopPc(struct GsNer* s, uint32_t mask, uint32_t insn, int32_t cyc) {
	s->cycles = cyc;
	return _gPopPc(s, mask, insn) ? s->cycles : GS_U_FAIL;
}

static __attribute__((noinline, unused)) int32_t _uLdm(struct GsNer* s, int rb, uint32_t mask, uint32_t insn, int32_t cyc) {
	s->cycles = cyc;
	return _gLdm(s, rb, mask, insn) ? s->cycles : GS_U_FAIL;
}

static __attribute__((noinline, unused)) int32_t _uStm(struct GsNer* s, int rb, uint32_t mask, uint32_t insn, int32_t cyc) {
	s->cycles = cyc;
	return _gStm(s, rb, mask, insn) ? s->cycles : GS_U_FAIL;
}

// bx / mov pc / add pc (the instruction's own 1 + S16 included).
static __attribute__((noinline, unused)) int32_t _uBx(struct GsNer* s, uint32_t target, int32_t cyc) {
	s->cycles = cyc;
	return _gBx(s, target) ? s->cycles : GS_U_FAIL;
}

static __attribute__((noinline, unused)) int32_t _uJump(struct GsNer* s, uint32_t target, int32_t cyc) {
	s->cycles = cyc;
	return _gJump(s, target, s->p) ? s->cycles : GS_U_FAIL;
}

// mul: the product in the low half (flags set by the caller).
static __attribute__((noinline, unused)) uint64_t _uMul(struct GsNer* s, uint32_t d, uint32_t n, uint32_t insn, int32_t cyc) {
	s->cycles = cyc;
	uint32_t value = _gMul(s, d, n, insn);
	return GU_PACK(s->cycles, value);
}

// Flag-setting ALU operations on the native's locals (isa-thumb.c).
#define GU_SUBS(D, M, NN) \
	do { \
		uint32_t m_ = (M), n_ = (NN), d_ = m_ - n_; \
		N = d_ >> 31; \
		Z = !d_; \
		C = m_ >= n_; \
		V = ((m_ ^ n_) & (m_ ^ d_)) >> 31; \
		D = d_; \
		cyc += P; \
	} while (0)
#define GU_ADDS(D, M, NN) \
	do { \
		uint32_t m_ = (M), n_ = (NN), d_ = m_ + n_; \
		N = d_ >> 31; \
		Z = !d_; \
		C = d_ < m_; \
		V = (~(m_ ^ n_) & (m_ ^ d_)) >> 31; \
		D = d_; \
		cyc += P; \
	} while (0)
#define GU_NZ(D, X) \
	do { \
		uint32_t nz_ = (X); /* not d_: callers pass their own d_ */ \
		N = nz_ >> 31; \
		Z = !nz_; \
		D = nz_; \
		cyc += P; \
	} while (0)
#define GU_LSL(D, M, IMM) \
	do { \
		uint32_t m_ = (M); \
		C = (m_ >> (32 - (IMM))) & 1; \
		GU_NZ(D, m_ << (IMM)); \
	} while (0)
#define GU_LSR(D, M, IMM) \
	do { \
		uint32_t m_ = (M); \
		C = (m_ >> ((IMM) - 1)) & 1; \
		GU_NZ(D, m_ >> (IMM)); \
	} while (0)
#define GU_ASR(D, M, IMM) \
	do { \
		uint32_t m_ = (M); \
		C = (m_ >> ((IMM) - 1)) & 1; \
		GU_NZ(D, (uint32_t) ((int32_t) m_ >> (IMM))); \
	} while (0)
// lsr #32 / asr #32 (immediate 0).
#define GU_LSR32(D, M) \
	do { \
		uint32_t m_ = (M); \
		C = m_ >> 31; \
		GU_NZ(D, 0); \
	} while (0)
#define GU_ASR32(D, M) \
	do { \
		uint32_t m_ = (M); \
		C = m_ >> 31; \
		GU_NZ(D, C ? 0xFFFFFFFFu : 0); \
	} while (0)
// Shifts by a register: one internal cycle more.
#define GU_LSLR(D, X, RS) \
	do { \
		uint32_t d_ = (X), rs_ = (RS) & 0xFF; \
		if (rs_) { \
			if (rs_ < 32) { \
				C = (d_ >> (32 - rs_)) & 1; \
				d_ <<= rs_; \
			} else { \
				C = rs_ > 32 ? 0 : d_ & 1; \
				d_ = 0; \
			} \
		} \
		++cyc; \
		GU_NZ(D, d_); \
	} while (0)
#define GU_LSRR(D, X, RS) \
	do { \
		uint32_t d_ = (X), rs_ = (RS) & 0xFF; \
		if (rs_) { \
			if (rs_ < 32) { \
				C = (d_ >> (rs_ - 1)) & 1; \
				d_ >>= rs_; \
			} else { \
				C = rs_ > 32 ? 0 : d_ >> 31; \
				d_ = 0; \
			} \
		} \
		++cyc; \
		GU_NZ(D, d_); \
	} while (0)
#define GU_ASRR(D, X, RS) \
	do { \
		uint32_t d_ = (X), rs_ = (RS) & 0xFF; \
		if (rs_) { \
			if (rs_ < 32) { \
				C = (d_ >> (rs_ - 1)) & 1; \
				d_ = (uint32_t) ((int32_t) d_ >> rs_); \
			} else { \
				C = d_ >> 31; \
				d_ = C ? 0xFFFFFFFFu : 0; \
			} \
		} \
		++cyc; \
		GU_NZ(D, d_); \
	} while (0)
#define GU_RORR(D, X, RS) \
	do { \
		uint32_t d_ = (X), rs_ = (RS) & 0xFF; \
		if (rs_) { \
			uint32_t r4_ = rs_ & 0x1F; \
			if (r4_) { \
				C = (d_ >> (r4_ - 1)) & 1; \
				d_ = (d_ >> r4_) | (d_ << (32 - r4_)); \
			} else { \
				C = d_ >> 31; \
			} \
		} \
		++cyc; \
		GU_NZ(D, d_); \
	} while (0)
#define GU_ADCS(D, M, NN) \
	do { \
		uint32_t m_ = (M), n_ = (NN), d_ = m_ + n_ + C; \
		N = d_ >> 31; \
		Z = !d_; \
		C = (m_ >> 31) + (n_ >> 31) > (d_ >> 31); \
		V = (~(m_ ^ n_) & (m_ ^ d_)) >> 31; \
		D = d_; \
		cyc += P; \
	} while (0)
#define GU_SBCS(D, M, NN) \
	do { \
		uint32_t m_ = (M), n_ = (NN), b_ = !C, d_ = m_ - n_ - b_; \
		N = d_ >> 31; \
		Z = !d_; \
		C = (uint64_t) m_ >= (uint64_t) n_ + b_; \
		V = ((m_ ^ n_) & (m_ ^ d_)) >> 31; \
		D = d_; \
		cyc += P; \
	} while (0)

/* Host flags (gen_native.py "flags": "host", the default): the ARM11 sets
 * N Z C V exactly as the GBA's ARM7 does for these operations, so the
 * guest flags live packed in F (cpsr layout, bits 31-28): each operation is
 * the host instruction plus an mrs; one that keeps C / V (logic, shifts by
 * 0, mul) first puts F back with msr. ARM-mode builds only. */
#define GH_NZCVT ((F >> 28) | ((uint32_t) taken << 4))
#define GH_SUBS(D, M, NN) \
	do { \
		__asm__("subs %0, %2, %3\n\tmrs %1, cpsr" : "=&r"(D), "=&r"(F) : "r"(M), "rI"(NN) : "cc"); \
		cyc += P; \
	} while (0)
#define GH_ADDS(D, M, NN) \
	do { \
		__asm__("adds %0, %2, %3\n\tmrs %1, cpsr" : "=&r"(D), "=&r"(F) : "r"(M), "rI"(NN) : "cc"); \
		cyc += P; \
	} while (0)
#define GH_CMP(M, NN) \
	do { \
		__asm__("cmp %1, %2\n\tmrs %0, cpsr" : "=r"(F) : "r"(M), "rI"(NN) : "cc"); \
		cyc += P; \
	} while (0)
#define GH_CMN(M, NN) \
	do { \
		__asm__("cmn %1, %2\n\tmrs %0, cpsr" : "=r"(F) : "r"(M), "rI"(NN) : "cc"); \
		cyc += P; \
	} while (0)
#define GH_NEGS(D, M) \
	do { \
		__asm__("rsbs %0, %2, #0\n\tmrs %1, cpsr" : "=&r"(D), "=&r"(F) : "r"(M) : "cc"); \
		cyc += P; \
	} while (0)
// N and Z from a value, C and V kept.
#define GH_NZ(D, X) \
	do { \
		__asm__("msr cpsr_f, %1\n\tmovs %0, %2\n\tmrs %1, cpsr" : "=&r"(D), "+r"(F) : "r"(X) : "cc"); \
		cyc += P; \
	} while (0)
#define GH_TST(M, NN) \
	do { \
		__asm__("msr cpsr_f, %0\n\ttst %1, %2\n\tmrs %0, cpsr" : "+r"(F) : "r"(M), "r"(NN) : "cc"); \
		cyc += P; \
	} while (0)
// Shifts by an immediate (1-31, or 32 for lsr / asr #0) and by a register
// (one internal cycle more); the carry as the shifter sets it.
#define GH_SHI(D, M, OP, IMM) \
	do { \
		__asm__("movs %0, %2, " OP " #" #IMM "\n\tmrs %1, cpsr" : "=&r"(D), "=&r"(F) : "r"(M) : "cc"); \
		cyc += P; \
	} while (0)
#define GH_SHR(D, M, OP, RS) \
	do { \
		__asm__("msr cpsr_f, %1\n\tmovs %0, %2, " OP " %3\n\tmrs %1, cpsr" : "=&r"(D), "+r"(F) : "r"(M), "r"(RS) \
		        : "cc"); \
		cyc += P + 1; \
	} while (0)
#define GH_ADCS(D, M, NN) \
	do { \
		__asm__("msr cpsr_f, %1\n\tadcs %0, %2, %3\n\tmrs %1, cpsr" : "=&r"(D), "+r"(F) : "r"(M), "r"(NN) : "cc"); \
		cyc += P; \
	} while (0)
#define GH_SBCS(D, M, NN) \
	do { \
		__asm__("msr cpsr_f, %1\n\tsbcs %0, %2, %3\n\tmrs %1, cpsr" : "=&r"(D), "+r"(F) : "r"(M), "r"(NN) : "cc"); \
		cyc += P; \
	} while (0)
// Conditions on F.
#define GH_N ((int32_t) F < 0)
#define GH_Z ((F >> 30) & 1)
#define GH_C ((F >> 29) & 1)
#define GH_V ((F >> 28) & 1)
#define GH_GE (!((F ^ (F << 3)) >> 31))
