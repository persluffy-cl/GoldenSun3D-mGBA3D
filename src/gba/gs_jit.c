/* Golden Sun 3D: Thumb ROM recompiler (for the Old 3DS).
 *
 * Executable memory: a page-aligned buffer made RWX with
 * svcControlProcessMemory (a real process handle; Luma allows it for
 * homebrew); after writing code the data cache is flushed and the
 * instruction cache invalidated in kernel mode (svcBackdoor).
 *
 * Blocks: straight Thumb code from the cartridge, translated to ARM. The
 * emulated state is exactly the interpreter's at every instruction boundary
 * the block can stop at:
 *  - guest registers stay in cpu->gprs; NZCV live in r5 (host CPSR format)
 *    and go back to cpu->cpsr on exit or around interpreter calls;
 *  - r6 holds cpu->cycles, r7 cpu->nextEvent; after each instruction the
 *    block leaves (PC and prefetch as ThumbStep would have them) when
 *    cycles >= nextEvent, the interpreter loop's own test;
 *  - loads and stores call the interpreter's GBAFast* functions with
 *    cpu->cycles, the PC and the prefetch words set as during the
 *    interpreter's step, then add their cycles the way the handler does;
 *  - anything else that isn't plain ALU (push/pop, ldm/stm, mul, bx, swi,
 *    signed loads ...) calls the interpreter's own handler for it;
 *  - every branch leaves through gsJitExitJump, which writes the PC as the
 *    handler does (ThumbWritePC: active region, idle loop, prefetch).
 * Translation stops before any PC or opcode the Thumb natives hook (arm.c).
 * Each block is checked against the code fetch wait states it was built for.
 */
#include <mgba-util/common.h>

#ifdef __3DS__
#include <3ds.h>
#include <malloc.h>
#include <stdio.h>
#include <string.h>

#include <mgba/internal/arm/arm.h>
#include <mgba/internal/arm/isa-inlines.h>
#include <mgba/internal/arm/isa-thumb.h>
#include <mgba/internal/gba/gba.h>
#include <mgba/internal/gba/memory.h>

uint32_t GBAFastLoad32(struct ARMCore* cpu, uint32_t address, int* cycleCounter);
uint32_t GBAFastLoad16(struct ARMCore* cpu, uint32_t address, int* cycleCounter);
uint32_t GBAFastLoad8(struct ARMCore* cpu, uint32_t address, int* cycleCounter);
void GBAFastStore32(struct ARMCore* cpu, uint32_t address, int32_t value, int* cycleCounter);
void GBAFastStore16(struct ARMCore* cpu, uint32_t address, int16_t value, int* cycleCounter);
void GBAFastStore8(struct ARMCore* cpu, uint32_t address, int8_t value, int* cycleCounter);
extern bool gsThumbHooked(uint32_t armPc, uint16_t opcode);

static Handle gsJitProcess;
static uint32_t* gsJitCode;
static size_t gsJitCodeSize;
static bool gsJitReady;
static bool gsJitFailed;

bool gsJitEnabled = false;
// ab.on's "off" checks (video.c): the interpreter only.
bool gsJitAbOff = false;
// Which kinds are translated (jitmask.on, perf builds); the rest call the
// interpreter's handler. Bits: 0 shift imm, 1 add/sub 3, 2 imm8 ops, 3 ALU,
// 4 high registers, 5 loads/stores, 6 add pc/sp, 7 sp adjust, 8 b<cond>,
// 9 b, 10 bl.
uint32_t gsJitMask = ~0u;
#define JIT_ON(BIT) (gsJitMask & (1u << (BIT)))
// Visits before a block is translated (jithot.on, perf builds): code that
// runs a few times only costs a translation and a cache sync.
unsigned gsJitHot = 8;
unsigned gsJitStats[8]; // entries, blocks, flushes, refused, retranslated, handler calls (translated), native ops (translated)

// Kernel mode (svcBackdoor): clean the whole data cache, invalidate the
// whole instruction cache and branch predictor. svcBackdoor runs this in
// supervisor mode on the user stack: an IRQ taken there makes the kernel
// panic (seen on the Old 3DS), so interrupts stay off until the SVC returns
// (its return restores the user CPSR), as RetroArch's 3DS port does.
static s32 _gsJitKernelCacheSync(void) {
	__asm__ volatile(
		"cpsid aif\n\t"
		"mov r0, #0\n\t"
		"mcr p15, 0, r0, c7, c10, 0\n\t" // clean entire data cache
		"mcr p15, 0, r0, c7, c10, 4\n\t" // data synchronization barrier
		"mcr p15, 0, r0, c7, c5, 0\n\t" // invalidate entire instruction cache
		"mcr p15, 0, r0, c7, c5, 6\n\t" // flush branch target cache
		"mcr p15, 0, r0, c7, c5, 4\n\t" // prefetch flush
		:
		:
		: "r0", "memory");
	return 0;
}

static Result _gsJitSvcInvalidateICache(void) {
	register Result r0 __asm__("r0");
	__asm__ volatile("svc 0x94" : "=r"(r0) : : "r1", "r2", "r3", "r12", "cc", "memory");
	return r0;
}

// 0 SVC 0x94 (as 2), 1 data cache flush only, 2 SVC 0x94,
// 3 svcBackdoor over the whole caches.
static int gsJitSyncMode = 0;

// Mode 0: the official data cache clean over the new lines, then Luma3DS's
// whole instruction cache invalidation (SVC 0x94; Azahar drops its own
// translations there too). Nothing by address: Luma's SVC 0x93 runs the line
// invalidation on the other core too, under another process's page tables,
// and the kernel faulted (Old 3DS); svcBackdoor callbacks made the kernel
// panic in an IRQ.

// Translation time (perf_det.log), in system ticks.
uint64_t gsJitTranslateTicks;

void gsJitSyncCode(void* start, size_t size) {
	svcFlushProcessDataCache(gsJitProcess, (u32) start, size);
	if (gsJitSyncMode == 0 || gsJitSyncMode == 2) {
		_gsJitSvcInvalidateICache();
	} else if (gsJitSyncMode == 3) {
		svcBackdoor(_gsJitKernelCacheSync);
	}
}

// Makes the code buffer; false (and logged) if the system refuses.
bool gsJitInit(size_t size, FILE* log) {
	if (gsJitReady) {
		return true;
	}
	if (gsJitFailed) {
		return false;
	}
	Result res = svcDuplicateHandle(&gsJitProcess, CUR_PROCESS_HANDLE);
	if (log) {
		fprintf(log, "svcDuplicateHandle: %08lX\n", (unsigned long) res);
	}
	if (R_FAILED(res)) {
		gsJitFailed = true;
		return false;
	}
	size = (size + 0xFFF) & ~0xFFFu;
	gsJitCode = memalign(0x1000, size);
	if (!gsJitCode) {
		if (log) {
			fprintf(log, "memalign failed\n");
		}
		gsJitFailed = true;
		return false;
	}
	res = svcControlProcessMemory(gsJitProcess, (u32) gsJitCode, (u32) gsJitCode, size, MEMOP_PROT,
	                              MEMPERM_READ | MEMPERM_WRITE | MEMPERM_EXECUTE);
	if (log) {
		fprintf(log, "svcControlProcessMemory RWX %p size %u: %08lX\n", (void*) gsJitCode, (unsigned) size, (unsigned long) res);
	}
	if (R_FAILED(res)) {
		free(gsJitCode);
		gsJitCode = NULL;
		gsJitFailed = true;
		return false;
	}
	gsJitCodeSize = size;
	gsJitReady = true;
	return true;
}

// Writes `mov r0, #value; bx lr` and calls it, with each cache sync mode.
void gsJitSelfTest(void) {
	FILE* log = fopen("sdmc:/3ds/mgba/jittest.log", "w");
	if (!log) {
		return;
	}
	if (!gsJitInit(1 << 20, log)) {
		fprintf(log, "init failed\n");
		fclose(log);
		return;
	}
	int mode;
	for (mode = 0; mode < 4; ++mode) {
		gsJitSyncMode = mode;
		uint32_t value = 40 + mode;
		gsJitCode[0] = 0xE3A00000u | value; // mov r0, #value
		gsJitCode[1] = 0xE12FFF1Eu; // bx lr
		gsJitSyncCode(gsJitCode, 8);
		int (*fn)(void) = (int (*)(void)) gsJitCode;
		int got = fn();
		fprintf(log, "mode %d (%s): expected %u got %d %s\n", mode,
		        mode == 0 ? "default" : mode == 1 ? "flush only" : mode == 2 ? "svc 0x94" : "svcBackdoor whole", (unsigned) value, got,
		        got == (int) value ? "OK" : "STALE");
		fflush(log);
	}
	gsJitSyncMode = 0;
	fclose(log);
}

/* ---- ARM encoding ---- */

#define R_CPU 4
#define R_FLAGS 5
#define R_CYC 6
#define R_NEXT 7
#define R_CTX 8
#define R_IP 12
#define R_SP 13
#define R_LR 14
#define R_PC 15

enum { C_EQ, C_NE, C_CS, C_CC, C_MI, C_PL, C_VS, C_VC, C_HI, C_LS, C_GE, C_LT, C_GT, C_LE, C_AL };
enum { DP_AND, DP_EOR, DP_SUB, DP_RSB, DP_ADD, DP_ADC, DP_SBC, DP_RSC, DP_TST, DP_TEQ, DP_CMP, DP_CMN, DP_ORR, DP_MOV, DP_BIC, DP_MVN };
enum { SH_LSL, SH_LSR, SH_ASR, SH_ROR };

// Data processing, register operand shifted by an immediate.
static uint32_t _dpReg(int cond, int op, int s, int rd, int rn, int rm, int shift, int amount) {
	return ((uint32_t) cond << 28) | ((uint32_t) op << 21) | ((uint32_t) s << 20) | ((uint32_t) rn << 16) | ((uint32_t) rd << 12) |
	       ((uint32_t) amount << 7) | ((uint32_t) shift << 5) | (uint32_t) rm;
}

// ... shifted by a register.
static uint32_t _dpRegShift(int cond, int op, int s, int rd, int rn, int rm, int shift, int rs) {
	return ((uint32_t) cond << 28) | ((uint32_t) op << 21) | ((uint32_t) s << 20) | ((uint32_t) rn << 16) | ((uint32_t) rd << 12) |
	       ((uint32_t) rs << 8) | ((uint32_t) shift << 5) | 0x10u | (uint32_t) rm;
}

// Rotated 8-bit immediate encoding of value, or -1.
static int _immEncode(uint32_t value) {
	int rot;
	for (rot = 0; rot < 16; ++rot) {
		uint32_t v = (value << (rot * 2)) | (rot ? value >> (32 - rot * 2) : 0);
		if (v <= 0xFF) {
			return (rot << 8) | (int) v;
		}
	}
	return -1;
}

static uint32_t _dpImm(int cond, int op, int s, int rd, int rn, int enc) {
	return ((uint32_t) cond << 28) | 0x02000000u | ((uint32_t) op << 21) | ((uint32_t) s << 20) | ((uint32_t) rn << 16) |
	       ((uint32_t) rd << 12) | (uint32_t) enc;
}

// ldr / str rd, [rn, #imm] (0 <= imm < 4096).
static uint32_t _ldrImm(int rd, int rn, int imm) {
	return 0xE5900000u | ((uint32_t) rn << 16) | ((uint32_t) rd << 12) | (uint32_t) imm;
}

static uint32_t _strImm(int rd, int rn, int imm) {
	return 0xE5800000u | ((uint32_t) rn << 16) | ((uint32_t) rd << 12) | (uint32_t) imm;
}

#define MRS_FLAGS (0xE10F0000u | (R_FLAGS << 12)) // mrs r5, cpsr
#define MSR_FLAGS (0xE128F000u | R_FLAGS) // msr cpsr_f, r5
#define BLX_IP 0xE12FFF3Cu

/* ---- Emitter ---- */

#define GS_JIT_MAX_INSNS 24
#define GS_JIT_MAX_LITS 192
#define GS_JIT_MAX_FIX 128

struct GsJitEmit {
	uint32_t* start;
	uint32_t* p;
	uint32_t* end;
	bool overflow;
	int nLits;
	struct {
		uint32_t* at;
		uint32_t value;
	} lits[GS_JIT_MAX_LITS];
	// Conditional branches to a static exit (the instruction at `address` not run).
	int nExits;
	struct {
		uint32_t* at;
		uint32_t address;
	} exits[GS_JIT_MAX_FIX];
};

// The shared code at the start of the buffer.
static uint32_t* gsJitEnterCode;
static uint32_t* gsJitExitAtCode; // r0 = address of the next instruction (not run)
static uint32_t* gsJitExitJumpCode; // r0 = branch target, r1 = the branch's cycles before the PC write
static uint32_t* gsJitExitRawCode; // state already written (interpreter handler branched)
static uint32_t* gsJitBlockStart; // where blocks begin

struct GsJitCtx {
	void* load32;
	void* load16;
	void* load8;
	void* store32;
	void* store16;
	void* store8;
	void* exitAt;
	void* exitJump;
};
static struct GsJitCtx gsJitCtx;
enum { CTX_LOAD32 = 0, CTX_LOAD16 = 4, CTX_LOAD8 = 8, CTX_STORE32 = 12, CTX_STORE16 = 16, CTX_STORE8 = 20, CTX_EXITAT = 24, CTX_EXITJUMP = 28 };

static int gsOffCpsr, gsOffCycles, gsOffNext, gsOffPrefetch0, gsOffPrefetch1;

static void _emit(struct GsJitEmit* e, uint32_t insn) {
	if (e->p >= e->end) {
		e->overflow = true;
		return;
	}
	*e->p++ = insn;
}

// Branch (cond) to an absolute code address.
static void _emitB(struct GsJitEmit* e, int cond, const uint32_t* target) {
	int32_t off = (int32_t) (target - (e->p + 2));
	_emit(e, ((uint32_t) cond << 28) | 0x0A000000u | ((uint32_t) off & 0x00FFFFFFu));
}

// rd = value (mov / mvn, else a literal).
static void _emitConst(struct GsJitEmit* e, int rd, uint32_t value) {
	int enc = _immEncode(value);
	if (enc >= 0) {
		_emit(e, _dpImm(C_AL, DP_MOV, 0, rd, 0, enc));
		return;
	}
	enc = _immEncode(~value);
	if (enc >= 0) {
		_emit(e, _dpImm(C_AL, DP_MVN, 0, rd, 0, enc));
		return;
	}
	if (e->nLits >= GS_JIT_MAX_LITS) {
		e->overflow = true;
		return;
	}
	e->lits[e->nLits].at = e->p;
	e->lits[e->nLits].value = value;
	++e->nLits;
	_emit(e, 0xE59F0000u | ((uint32_t) rd << 12)); // ldr rd, [pc, #patched]
}

// rd = rn + value (no flags), in up to two adds / subs, else via ip.
static void _emitAddConst(struct GsJitEmit* e, int rd, int rn, int32_t value) {
	if (!value) {
		if (rd != rn) {
			_emit(e, _dpReg(C_AL, DP_MOV, 0, rd, 0, rn, SH_LSL, 0));
		}
		return;
	}
	int enc = _immEncode(value >= 0 ? (uint32_t) value : (uint32_t) -value);
	if (enc >= 0) {
		_emit(e, _dpImm(C_AL, value >= 0 ? DP_ADD : DP_SUB, 0, rd, rn, enc));
		return;
	}
	_emitConst(e, R_IP, (uint32_t) value);
	_emit(e, _dpReg(C_AL, DP_ADD, 0, rd, rn, R_IP, SH_LSL, 0));
}

// rd = guest register r (the PC reads as the instruction's address + 4).
static void _emitGetReg(struct GsJitEmit* e, int rd, int r, uint32_t pcValue) {
	if (r == 15) {
		_emitConst(e, rd, pcValue);
	} else {
		_emit(e, _ldrImm(rd, R_CPU, r * 4));
	}
}

static void _emitSetReg(struct GsJitEmit* e, int r, int rs) {
	_emit(e, _strImm(rs, R_CPU, r * 4));
}

// cpu->cpsr NZCV = r5's (uses r1, r2).
static void _emitStoreFlags(struct GsJitEmit* e) {
	_emit(e, _ldrImm(1, R_CPU, gsOffCpsr));
	_emit(e, _dpImm(C_AL, DP_BIC, 0, 1, 1, _immEncode(0xF0000000u)));
	_emit(e, _dpImm(C_AL, DP_AND, 0, 2, R_FLAGS, _immEncode(0xF0000000u)));
	_emit(e, _dpReg(C_AL, DP_ORR, 0, 1, 1, 2, SH_LSL, 0));
	_emit(e, _strImm(1, R_CPU, gsOffCpsr));
}

// After the instruction: r6 += cycles, then leave if r6 >= nextEvent.
static void _emitEndInsn(struct GsJitEmit* e, int32_t cycles, uint32_t nextAddress) {
	if (cycles) {
		_emitAddConst(e, R_CYC, R_CYC, cycles);
	}
	_emit(e, _dpReg(C_AL, DP_CMP, 1, 0, R_CYC, R_NEXT, SH_LSL, 0));
	if (e->nExits >= GS_JIT_MAX_FIX) {
		e->overflow = true;
		return;
	}
	e->exits[e->nExits].at = e->p;
	e->exits[e->nExits].address = nextAddress;
	++e->nExits;
	_emit(e, ((uint32_t) C_GE << 28) | 0x0A000000u); // bge stub (patched)
}

// Leave to the interpreter before the instruction at `address`.
static void _emitExitAt(struct GsJitEmit* e, uint32_t address) {
	_emitConst(e, 0, address);
	_emitB(e, C_AL, gsJitExitAtCode);
}

// The interpreter's state as during its step for the instruction at a:
// cpu->cycles (start), PC = a + 4, prefetch = the next two halfwords.
static void _emitStepState(struct GsJitEmit* e, uint32_t a, uint16_t op2, uint16_t op4) {
	_emit(e, _strImm(R_CYC, R_CPU, gsOffCycles));
	_emitConst(e, 0, a + 4);
	_emit(e, _strImm(0, R_CPU, 15 * 4));
	_emitConst(e, 0, op2);
	_emit(e, _strImm(0, R_CPU, gsOffPrefetch0));
	_emitConst(e, 0, op4);
	_emit(e, _strImm(0, R_CPU, gsOffPrefetch1));
}

/* ---- Translation ---- */

struct GsJitBlock {
	uint32_t address;
	uint32_t* code;
	int16_t seq16;
	int16_t nonseq16;
	uint16_t visits;
	uint8_t refused;
};

#define GS_JIT_TABLE 16384
static struct GsJitBlock gsJitTable[GS_JIT_TABLE];
static int gsJitTableUsed;
static uint32_t* gsJitPos;

static uint16_t _romHalf(struct ARMCore* cpu, uint32_t address) {
	uint16_t v;
	LOAD_16(v, address & cpu->memory.activeMask, cpu->memory.activeRegion);
	return v;
}

// Loads / stores through GBAFast*: kind 0-5 = ld32 ld16 ld8 st32 st16 st8.
static void _emitMemory(struct GsJitEmit* e, struct ARMCore* cpu, uint32_t a, int kind, int rd, int base, int32_t offset,
                        int indexReg, int32_t prefetch, int32_t nsMinusS) {
	_emitStepState(e, a, _romHalf(cpu, a + 2), _romHalf(cpu, a + 4));
	// int currentCycles = THUMB_PREFETCH_CYCLES, at [sp]
	_emitConst(e, 0, (uint32_t) prefetch);
	_emit(e, _strImm(0, R_SP, 0));
	// r1 = address
	_emitGetReg(e, 1, base, (a + 4) & ~3u);
	if (indexReg >= 0) {
		_emitGetReg(e, 2, indexReg, a + 4);
		_emit(e, _dpReg(C_AL, DP_ADD, 0, 1, 1, 2, SH_LSL, 0));
	} else {
		_emitAddConst(e, 1, 1, offset);
	}
	_emit(e, _dpReg(C_AL, DP_MOV, 0, 0, 0, R_CPU, SH_LSL, 0));
	if (kind >= 3) {
		_emitGetReg(e, 2, rd, a + 4);
		// The value as the handler passes it (int8_t / int16_t parameter).
		if (kind == 4) {
			_emit(e, _dpReg(C_AL, DP_MOV, 0, 2, 0, 2, SH_LSL, 16));
			_emit(e, _dpReg(C_AL, DP_MOV, 0, 2, 0, 2, SH_ASR, 16));
		} else if (kind == 5) {
			_emit(e, _dpReg(C_AL, DP_MOV, 0, 2, 0, 2, SH_LSL, 24));
			_emit(e, _dpReg(C_AL, DP_MOV, 0, 2, 0, 2, SH_ASR, 24));
		}
		_emit(e, _dpReg(C_AL, DP_MOV, 0, 3, 0, R_SP, SH_LSL, 0));
	} else {
		_emit(e, _dpReg(C_AL, DP_MOV, 0, 2, 0, R_SP, SH_LSL, 0));
	}
	static const int ctxOff[6] = { CTX_LOAD32, CTX_LOAD16, CTX_LOAD8, CTX_STORE32, CTX_STORE16, CTX_STORE8 };
	_emit(e, _ldrImm(R_IP, R_CTX, ctxOff[kind]));
	_emit(e, BLX_IP);
	if (kind < 3) {
		_emitSetReg(e, rd, 0);
	}
	// cycles = cpu->cycles + currentCycles + (N - S); nextEvent may have moved
	_emit(e, _ldrImm(R_CYC, R_CPU, gsOffCycles));
	_emit(e, _ldrImm(0, R_SP, 0));
	_emit(e, _dpReg(C_AL, DP_ADD, 0, R_CYC, R_CYC, 0, SH_LSL, 0));
	_emit(e, _ldrImm(R_NEXT, R_CPU, gsOffNext));
	_emitEndInsn(e, nsMinusS, a + 2);
}

// The interpreter's own handler for the instruction at a; afterwards, if it
// wrote the PC, leave as it left things; else carry on.
static void _emitHandler(struct GsJitEmit* e, struct ARMCore* cpu, uint32_t a, uint16_t op) {
	_emitStoreFlags(e);
	_emitStepState(e, a, _romHalf(cpu, a + 2), _romHalf(cpu, a + 4));
	_emit(e, _dpReg(C_AL, DP_MOV, 0, 0, 0, R_CPU, SH_LSL, 0));
	_emitConst(e, 1, op);
	_emitConst(e, R_IP, (uint32_t) _thumbTable[op >> 6]);
	_emit(e, BLX_IP);
	_emit(e, _ldrImm(R_FLAGS, R_CPU, gsOffCpsr));
	_emit(e, _ldrImm(R_CYC, R_CPU, gsOffCycles));
	_emit(e, _ldrImm(R_NEXT, R_CPU, gsOffNext));
	_emit(e, _ldrImm(0, R_CPU, 15 * 4));
	_emitConst(e, 1, a + 4);
	_emit(e, _dpReg(C_AL, DP_CMP, 1, 0, 0, 1, SH_LSL, 0));
	_emitB(e, C_NE, gsJitExitRawCode);
	_emitEndInsn(e, 0, a + 2);
	++gsJitStats[5];
}

// A branch out of the block to target (r0), the instruction's cycles so far
// in r6; gsJitExitJump writes the PC and adds ThumbWritePC's cycles.
static void _emitJump(struct GsJitEmit* e, int32_t prefetch) {
	_emitConst(e, 1, (uint32_t) prefetch);
	_emitB(e, C_AL, gsJitExitJumpCode);
}

// Translates from a; false if nothing could be (first instruction hooked).
static bool _gsJitTranslateN(struct ARMCore* cpu, struct GsJitBlock* block, int maxInsns) {
	uint32_t a = block->address;
	int32_t seq16 = cpu->memory.activeSeqCycles16;
	int32_t nonseq16 = cpu->memory.activeNonseqCycles16;
	int32_t prefetch = 1 + seq16;
	int32_t nsMinusS = nonseq16 - seq16;
	struct GBA* gba = (struct GBA*) cpu->master;
	uint32_t regionEnd = (a & ~(GBA_SIZE_ROM0 - 1)) + gba->memory.romSize;
	if (gsJitPos + 4096 > gsJitCode + gsJitCodeSize / 4) {
		return false;
	}
	struct GsJitEmit* e = malloc(sizeof(*e));
	if (!e) {
		return false;
	}
	memset(e, 0, sizeof(*e));
	e->start = gsJitPos;
	e->p = gsJitPos;
	e->end = gsJitPos + 4000;
	int n;
	bool ended = false;
	for (n = 0; n < maxInsns && !ended && !e->overflow; ++n, a += 2) {
		if (a + 6 > regionEnd) {
			_emitExitAt(e, a);
			ended = true;
			break;
		}
		uint16_t op = _romHalf(cpu, a);
		if (gsThumbHooked(a + 2, op)) {
			if (!n) {
				free(e);
				return false;
			}
			_emitExitAt(e, a);
			ended = true;
			break;
		}
		uint32_t pcValue = a + 4;
		int rd = op & 7;
		int rs = (op >> 3) & 7;
		static const int8_t kindBit[32] = { 0, 0, 0, 1, 2, 2, 2, 2, 3, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 6, 6, 7, -1, -1, -1, 8, 8, 9, -1, 10, 10 };
		int kb = kindBit[op >> 11];
		if (kb < 0 || !JIT_ON(kb) || ((op >> 11) == 0x08 && ((op >> 10) & 1) && !JIT_ON(4))) {
			_emitHandler(e, cpu, a, op);
			if ((op >> 11) == 0x1C || (op >> 11) == 0x1F || ((op & 0xFF87) == 0x4687) || ((op & 0xFF00) == 0x4700)) {
				// An unconditional branch: the handler always leaves.
				_emitExitAt(e, a + 2);
				ended = true;
			}
			continue;
		}
		switch (op >> 11) {
		case 0x00: // lsl rd, rs, #imm
		case 0x01: // lsr
		case 0x02: { // asr
			int imm = (op >> 6) & 0x1F;
			_emit(e, _ldrImm(0, R_CPU, rs * 4));
			_emit(e, MSR_FLAGS);
			_emit(e, _dpReg(C_AL, DP_MOV, 1, 0, 0, 0, op >> 11, imm));
			_emit(e, MRS_FLAGS);
			_emitSetReg(e, rd, 0);
			_emitEndInsn(e, prefetch, a + 2);
			break;
		}
		case 0x03: { // add / sub, register or 3-bit immediate
			bool sub = (op >> 9) & 1;
			_emit(e, _ldrImm(0, R_CPU, rs * 4));
			if ((op >> 10) & 1) {
				_emit(e, _dpImm(C_AL, sub ? DP_SUB : DP_ADD, 1, 0, 0, (op >> 6) & 7));
			} else {
				_emit(e, _ldrImm(1, R_CPU, ((op >> 6) & 7) * 4));
				_emit(e, _dpReg(C_AL, sub ? DP_SUB : DP_ADD, 1, 0, 0, 1, SH_LSL, 0));
			}
			_emit(e, MRS_FLAGS);
			_emitSetReg(e, rd, 0);
			_emitEndInsn(e, prefetch, a + 2);
			break;
		}
		case 0x04: // mov rd, #imm8
		case 0x05: // cmp
		case 0x06: // add
		case 0x07: { // sub
			int r = (op >> 8) & 7;
			int imm = op & 0xFF;
			int kind = (op >> 11) & 3;
			if (kind == 0) {
				_emit(e, MSR_FLAGS);
				_emit(e, _dpImm(C_AL, DP_MOV, 1, 0, 0, imm));
			} else {
				_emit(e, _ldrImm(0, R_CPU, r * 4));
				_emit(e, _dpImm(C_AL, kind == 1 ? DP_CMP : kind == 2 ? DP_ADD : DP_SUB, 1, kind == 1 ? 0 : 0, 0, imm));
			}
			_emit(e, MRS_FLAGS);
			if (kind != 1) {
				_emitSetReg(e, r, 0);
			}
			_emitEndInsn(e, prefetch, a + 2);
			break;
		}
		case 0x08:
			if (!((op >> 10) & 1)) {
				// ALU: rd op= rs
				int alu = (op >> 6) & 0xF;
				if (alu == 0xD) { // mul: its wait depends on the value
					_emitHandler(e, cpu, a, op);
					break;
				}
				_emit(e, _ldrImm(0, R_CPU, rd * 4));
				_emit(e, _ldrImm(1, R_CPU, rs * 4));
				_emit(e, MSR_FLAGS);
				int32_t extra = 0;
				bool write = true;
				switch (alu) {
				case 0x0: _emit(e, _dpReg(C_AL, DP_AND, 1, 0, 0, 1, SH_LSL, 0)); break;
				case 0x1: _emit(e, _dpReg(C_AL, DP_EOR, 1, 0, 0, 1, SH_LSL, 0)); break;
				case 0x2: _emit(e, _dpRegShift(C_AL, DP_MOV, 1, 0, 0, 0, SH_LSL, 1)); extra = 1; break;
				case 0x3: _emit(e, _dpRegShift(C_AL, DP_MOV, 1, 0, 0, 0, SH_LSR, 1)); extra = 1; break;
				case 0x4: _emit(e, _dpRegShift(C_AL, DP_MOV, 1, 0, 0, 0, SH_ASR, 1)); extra = 1; break;
				case 0x5: _emit(e, _dpReg(C_AL, DP_ADC, 1, 0, 0, 1, SH_LSL, 0)); break;
				case 0x6: _emit(e, _dpReg(C_AL, DP_SBC, 1, 0, 0, 1, SH_LSL, 0)); break;
				case 0x7: _emit(e, _dpRegShift(C_AL, DP_MOV, 1, 0, 0, 0, SH_ROR, 1)); extra = 1; break;
				case 0x8: _emit(e, _dpReg(C_AL, DP_TST, 1, 0, 0, 1, SH_LSL, 0)); write = false; break;
				case 0x9: _emit(e, _dpImm(C_AL, DP_RSB, 1, 0, 1, 0)); break; // neg: rd = 0 - rs
				case 0xA: _emit(e, _dpReg(C_AL, DP_CMP, 1, 0, 0, 1, SH_LSL, 0)); write = false; break;
				case 0xB: _emit(e, _dpReg(C_AL, DP_CMN, 1, 0, 0, 1, SH_LSL, 0)); write = false; break;
				case 0xC: _emit(e, _dpReg(C_AL, DP_ORR, 1, 0, 0, 1, SH_LSL, 0)); break;
				case 0xE: _emit(e, _dpReg(C_AL, DP_BIC, 1, 0, 0, 1, SH_LSL, 0)); break;
				default: _emit(e, _dpReg(C_AL, DP_MVN, 1, 0, 0, 1, SH_LSL, 0)); break;
				}
				_emit(e, MRS_FLAGS);
				if (write) {
					_emitSetReg(e, rd, 0);
				}
				_emitEndInsn(e, prefetch + extra, a + 2);
				break;
			} else {
				// High registers: add, cmp, mov, bx
				int h = (op >> 8) & 3;
				int hd = (op & 7) | ((op >> 4) & 8);
				int hm = (op >> 3) & 0xF;
				if (h == 3) { // bx: the handler, then the PC it wrote
					_emitHandler(e, cpu, a, op);
					_emitExitAt(e, a + 2);
					ended = true;
					break;
				}
				_emitGetReg(e, 1, hm, pcValue);
				if (h == 1) {
					_emitGetReg(e, 0, hd, pcValue);
					_emit(e, _dpReg(C_AL, DP_CMP, 1, 0, 0, 1, SH_LSL, 0));
					_emit(e, MRS_FLAGS);
					_emitEndInsn(e, prefetch, a + 2);
					break;
				}
				if (h == 0) {
					_emitGetReg(e, 0, hd, pcValue);
					_emit(e, _dpReg(C_AL, DP_ADD, 0, 0, 0, 1, SH_LSL, 0));
				} else {
					_emit(e, _dpReg(C_AL, DP_MOV, 0, 0, 0, 1, SH_LSL, 0));
				}
				if (hd == 15) {
					_emitJump(e, prefetch);
					ended = true;
					break;
				}
				_emitSetReg(e, hd, 0);
				_emitEndInsn(e, prefetch, a + 2);
			}
			break;
		case 0x09: // ldr rd, [pc, #imm]
			_emitMemory(e, cpu, a, 0, (op >> 8) & 7, 15, (op & 0xFF) << 2, -1, prefetch, nsMinusS);
			break;
		case 0x0A:
		case 0x0B: { // register offset: str strh strb ldrsb ldr ldrh ldrb ldrsh
			int sub = (op >> 9) & 7;
			int rm = (op >> 6) & 7;
			static const int kinds[8] = { 3, 4, 5, -1, 0, 1, 2, -1 };
			if (kinds[sub] < 0) {
				_emitHandler(e, cpu, a, op);
			} else {
				_emitMemory(e, cpu, a, kinds[sub], rd, rs, 0, rm, prefetch, nsMinusS);
			}
			break;
		}
		case 0x0C: _emitMemory(e, cpu, a, 3, rd, rs, ((op >> 6) & 0x1F) * 4, -1, prefetch, nsMinusS); break;
		case 0x0D: _emitMemory(e, cpu, a, 0, rd, rs, ((op >> 6) & 0x1F) * 4, -1, prefetch, nsMinusS); break;
		case 0x0E: _emitMemory(e, cpu, a, 5, rd, rs, (op >> 6) & 0x1F, -1, prefetch, nsMinusS); break;
		case 0x0F: _emitMemory(e, cpu, a, 2, rd, rs, (op >> 6) & 0x1F, -1, prefetch, nsMinusS); break;
		case 0x10: _emitMemory(e, cpu, a, 4, rd, rs, ((op >> 6) & 0x1F) * 2, -1, prefetch, nsMinusS); break;
		case 0x11: _emitMemory(e, cpu, a, 1, rd, rs, ((op >> 6) & 0x1F) * 2, -1, prefetch, nsMinusS); break;
		case 0x12: _emitMemory(e, cpu, a, 3, (op >> 8) & 7, 13, (op & 0xFF) << 2, -1, prefetch, nsMinusS); break;
		case 0x13: _emitMemory(e, cpu, a, 0, (op >> 8) & 7, 13, (op & 0xFF) << 2, -1, prefetch, nsMinusS); break;
		case 0x14: // add rd, pc, #imm
			_emitConst(e, 0, (pcValue & ~3u) + ((op & 0xFF) << 2));
			_emitSetReg(e, (op >> 8) & 7, 0);
			_emitEndInsn(e, prefetch, a + 2);
			break;
		case 0x15: // add rd, sp, #imm
			_emit(e, _ldrImm(0, R_CPU, 13 * 4));
			_emitAddConst(e, 0, 0, (op & 0xFF) << 2);
			_emitSetReg(e, (op >> 8) & 7, 0);
			_emitEndInsn(e, prefetch, a + 2);
			break;
		case 0x16:
			if ((op & 0xFF00) == 0xB000) { // add / sub sp, #imm
				_emit(e, _ldrImm(0, R_CPU, 13 * 4));
				_emitAddConst(e, 0, 0, (op & 0x80) ? -((op & 0x7F) << 2) : ((op & 0x7F) << 2));
				_emitSetReg(e, 13, 0);
				_emitEndInsn(e, prefetch, a + 2);
				break;
			}
			_emitHandler(e, cpu, a, op); // push
			break;
		case 0x1A:
		case 0x1B: { // b<cond>
			int cond = (op >> 8) & 0xF;
			if (cond >= 0xE) {
				_emitHandler(e, cpu, a, op); // swi / undefined
				break;
			}
			uint32_t target = pcValue + (((int32_t) (int8_t) (op & 0xFF)) << 1);
			_emit(e, MSR_FLAGS);
			// Not taken: skip the jump; patched below.
			uint32_t* skip = e->p;
			_emit(e, 0);
			_emitConst(e, 0, target);
			_emitJump(e, prefetch);
			if (!e->overflow) {
				int32_t off = (int32_t) (e->p - (skip + 2));
				*skip = ((uint32_t) (cond ^ 1) << 28) | 0x0A000000u | ((uint32_t) off & 0x00FFFFFFu);
			}
			_emitEndInsn(e, prefetch, a + 2);
			break;
		}
		case 0x1C: { // b
			int32_t imm = ((int32_t) ((op & 0x7FF) << 21)) >> 20;
			_emitConst(e, 0, pcValue + imm);
			_emitJump(e, prefetch);
			ended = true;
			break;
		}
		case 0x1E: { // bl, first half: lr = pc + (imm << 12)
			int32_t imm = ((int32_t) ((op & 0x7FF) << 21)) >> 9;
			_emitConst(e, 0, pcValue + imm);
			_emitSetReg(e, 14, 0);
			_emitEndInsn(e, prefetch, a + 2);
			break;
		}
		case 0x1F: // bl, second half: pc = lr + (imm << 1), lr = next | 1
			_emit(e, _ldrImm(0, R_CPU, 14 * 4));
			_emitAddConst(e, 0, 0, (op & 0x7FF) << 1);
			_emitConst(e, 1, pcValue - 1);
			_emitSetReg(e, 14, 1);
			_emitJump(e, prefetch);
			ended = true;
			break;
		default: // push / pop (0x17), stmia / ldmia (0x18, 0x19), 0x1D
			_emitHandler(e, cpu, a, op);
			break;
		}
	}
	if (!ended && !e->overflow) {
		_emitExitAt(e, a);
	}
	// Stubs for the static exits, then the literal pool.
	int i;
	for (i = 0; i < e->nExits && !e->overflow; ++i) {
		uint32_t* stub = e->p;
		_emitConst(e, 0, e->exits[i].address);
		_emitB(e, C_AL, gsJitExitAtCode);
		int32_t off = (int32_t) (stub - (e->exits[i].at + 2));
		*e->exits[i].at = (*e->exits[i].at & 0xFF000000u) | ((uint32_t) off & 0x00FFFFFFu);
	}
	for (i = 0; i < e->nLits && !e->overflow; ++i) {
		uint32_t* lit = e->p;
		_emit(e, e->lits[i].value);
		int32_t off = (int32_t) ((uint8_t*) lit - (uint8_t*) (e->lits[i].at + 2));
		if (off < 0 || off > 4095) {
			e->overflow = true;
			break;
		}
		*e->lits[i].at |= (uint32_t) off;
	}
	if (e->overflow) {
		// The retry goes after this attempt (never rewrite code in place).
		gsJitPos = e->p < e->end ? e->p : e->end;
		free(e);
		return false;
	}
	block->code = e->start;
	block->seq16 = seq16;
	block->nonseq16 = nonseq16;
	gsJitSyncCode(e->start, (e->p - e->start) * 4);
	gsJitPos = e->p;
	free(e);
	++gsJitStats[1];
	return true;
}

// Shorter blocks when one doesn't fit (literals within 4KB of their loads).
static bool _gsJitTranslate(struct ARMCore* cpu, struct GsJitBlock* block) {
	int max;
	int first = (gsJitMask >> 16) & 0xFF;
	if (!first || first > GS_JIT_MAX_INSNS) {
		first = GS_JIT_MAX_INSNS;
	}
	for (max = first; max >= 1; max /= 2) {
		if (_gsJitTranslateN(cpu, block, max)) {
			return true;
		}
	}
	return false;
}

/* ---- Shared code, helpers, dispatch ---- */

static void _gsJitExitAt(struct ARMCore* cpu, uint32_t address) {
	cpu->gprs[ARM_PC] = address + WORD_SIZE_THUMB;
	LOAD_16(cpu->prefetch[0], address & cpu->memory.activeMask, cpu->memory.activeRegion);
	LOAD_16(cpu->prefetch[1], (address + WORD_SIZE_THUMB) & cpu->memory.activeMask, cpu->memory.activeRegion);
}

// cpu->cycles is the branch's start; as the handler: += its prefetch cycles
// + ThumbWritePC's, the PC write in between (the same cycle count it sees).
static void _gsJitExitJump(struct ARMCore* cpu, uint32_t target, int32_t prefetch) {
	cpu->gprs[ARM_PC] = target;
	int32_t cycles = prefetch + ThumbWritePC(cpu);
	cpu->cycles += cycles;
}

static void _gsJitWriteShared(void) {
	struct GsJitEmit* e = malloc(sizeof(*e));
	memset(e, 0, sizeof(*e));
	e->start = gsJitCode;
	e->p = gsJitCode;
	e->end = gsJitCode + 256;
	// enter(cpu, code, ctx)
	gsJitEnterCode = e->p;
	_emit(e, 0xE92D5FF0u); // push {r4-r12, lr}
	_emit(e, 0xE24DD008u); // sub sp, sp, #8
	_emit(e, _dpReg(C_AL, DP_MOV, 0, R_CPU, 0, 0, SH_LSL, 0));
	_emit(e, _dpReg(C_AL, DP_MOV, 0, R_CTX, 0, 2, SH_LSL, 0));
	_emit(e, _ldrImm(R_FLAGS, R_CPU, gsOffCpsr));
	_emit(e, _ldrImm(R_CYC, R_CPU, gsOffCycles));
	_emit(e, _ldrImm(R_NEXT, R_CPU, gsOffNext));
	_emit(e, 0xE12FFF11u); // bx r1
	// epilogue
	uint32_t* epilogue = e->p;
	_emit(e, 0xE28DD008u); // add sp, sp, #8
	_emit(e, 0xE8BD9FF0u); // pop {r4-r12, pc}
	// exitAt: r0 = address
	gsJitExitAtCode = e->p;
	_emit(e, _strImm(R_CYC, R_CPU, gsOffCycles));
	_emitStoreFlags(e);
	_emit(e, _dpReg(C_AL, DP_MOV, 0, 1, 0, 0, SH_LSL, 0));
	_emit(e, _dpReg(C_AL, DP_MOV, 0, 0, 0, R_CPU, SH_LSL, 0));
	_emit(e, _ldrImm(R_IP, R_CTX, CTX_EXITAT));
	_emit(e, BLX_IP);
	_emitB(e, C_AL, epilogue);
	// exitJump: r0 = target, r1 = extra cycles of the branch (0: already in r6)
	gsJitExitJumpCode = e->p;
	_emit(e, _strImm(R_CYC, R_CPU, gsOffCycles));
	_emit(e, _dpReg(C_AL, DP_MOV, 0, 3, 0, 1, SH_LSL, 0));
	_emitStoreFlags(e);
	_emit(e, _dpReg(C_AL, DP_MOV, 0, 2, 0, 3, SH_LSL, 0));
	_emit(e, _dpReg(C_AL, DP_MOV, 0, 1, 0, 0, SH_LSL, 0));
	_emit(e, _dpReg(C_AL, DP_MOV, 0, 0, 0, R_CPU, SH_LSL, 0));
	_emit(e, _ldrImm(R_IP, R_CTX, CTX_EXITJUMP));
	_emit(e, BLX_IP);
	_emitB(e, C_AL, epilogue);
	// exitRaw
	gsJitExitRawCode = e->p;
	_emitB(e, C_AL, epilogue);
	gsJitBlockStart = gsJitCode + 256;
	gsJitSyncCode(gsJitCode, 256 * 4);
	free(e);
}

static void _gsJitFlush(void) {
	memset(gsJitTable, 0, sizeof(gsJitTable));
	gsJitTableUsed = 0;
	gsJitPos = gsJitBlockStart;
	++gsJitStats[2];
}

// New game (gba.c reset path through gsHooksSetGame): forget all blocks.
void gsJitReset(void) {
	if (gsJitReady && gsJitBlockStart) {
		_gsJitFlush();
	}
}

static void _gsJitSetup(void) {
	if (!gsJitInit(4 << 20, NULL)) {
		return;
	}
	gsOffCpsr = offsetof(struct ARMCore, cpsr);
	gsOffCycles = offsetof(struct ARMCore, cycles);
	gsOffNext = offsetof(struct ARMCore, nextEvent);
	gsOffPrefetch0 = offsetof(struct ARMCore, prefetch[0]);
	gsOffPrefetch1 = offsetof(struct ARMCore, prefetch[1]);
	gsJitCtx.load32 = (void*) GBAFastLoad32;
	gsJitCtx.load16 = (void*) GBAFastLoad16;
	gsJitCtx.load8 = (void*) GBAFastLoad8;
	gsJitCtx.store32 = (void*) GBAFastStore32;
	gsJitCtx.store16 = (void*) GBAFastStore16;
	gsJitCtx.store8 = (void*) GBAFastStore8;
	gsJitCtx.exitAt = (void*) _gsJitExitAt;
	gsJitCtx.exitJump = (void*) _gsJitExitJump;
	_gsJitWriteShared();
	_gsJitFlush();
	gsJitStats[2] = 0;
}

static struct GsJitBlock* _gsJitLookup(uint32_t address) {
	uint32_t h = (address >> 1) * 2654435761u;
	unsigned i = (h >> 18) & (GS_JIT_TABLE - 1);
	int n;
	for (n = 0; n < 32; ++n, i = (i + 1) & (GS_JIT_TABLE - 1)) {
		struct GsJitBlock* b = &gsJitTable[i];
		if (b->address == address) {
			return b;
		}
		if (!b->address) {
			if (gsJitTableUsed > GS_JIT_TABLE * 3 / 4) {
				_gsJitFlush();
				return _gsJitLookup(address);
			}
			b->address = address;
			++gsJitTableUsed;
			return b;
		}
	}
	_gsJitFlush();
	return _gsJitLookup(address);
}

typedef void (*GsJitEnter)(struct ARMCore* cpu, uint32_t* code, struct GsJitCtx* ctx);

// From ARMRunLoop's Thumb loop, before ThumbStep, when no hook took the
// step: runs the block for the instruction about to execute, if it is in
// the cartridge. False: the interpreter steps it.
bool gsJitRun(struct ARMCore* cpu) {
	if (gsJitAbOff) {
		return false;
	}
	uint32_t address = cpu->gprs[ARM_PC] - WORD_SIZE_THUMB;
	uint32_t region = address >> BASE_OFFSET;
	if (region < GBA_REGION_ROM0 || region > GBA_REGION_ROM2_EX) {
		return false;
	}
	if (UNLIKELY(!gsJitBlockStart)) {
		_gsJitSetup();
		if (!gsJitBlockStart) {
			gsJitEnabled = false;
			return false;
		}
	}
	struct GsJitBlock* b = _gsJitLookup(address);
	if (b->refused) {
		return false;
	}
	if (!b->code || b->seq16 != (int32_t) cpu->memory.activeSeqCycles16 || b->nonseq16 != (int32_t) cpu->memory.activeNonseqCycles16) {
		if (b->code) {
			++gsJitStats[4];
		} else if (++b->visits < gsJitHot) {
			return false;
		}
		uint64_t t0 = svcGetSystemTick();
		if (gsJitPos + 4096 > gsJitCode + gsJitCodeSize / 4) {
			_gsJitFlush();
			b = _gsJitLookup(address);
		}
		bool ok = _gsJitTranslate(cpu, b);
		gsJitTranslateTicks += svcGetSystemTick() - t0;
		if (!ok) {
			b->refused = 1;
			++gsJitStats[3];
			return false;
		}
	}
	++gsJitStats[0];
	((GsJitEnter) gsJitEnterCode)(cpu, b->code, &gsJitCtx);
	return true;
}
#endif
