/* Native skipping of dead particles in Golden Sun's battle-effect particle
 * loops (summons, Psynergy, Djinn). Each effect walks a fixed array of
 * 28-byte particles (512 or 1024 of them) every frame from ROM Thumb code,
 * and most slots are empty, so most of the loop is just this:
 *
 *   hd: ldr  rX, [rP, #24]          or   hd: movs rK, #1
 *       cmp  rX, #0                           ldr  rX, [rP, #24]
 *       ble  skip   (life <= 0)               negs rK, rK
 *       ...                                   cmp  rX, rK
 *                                             beq  skip   (life == -1)
 *                                             ...
 *   skip: movs rA, #1 ; movs rB, #imm ; add rC, rA ; lsls rB, rB, #n
 *         adds rP, #28 ; cmp rC, rB ; bne hd
 *
 * Nereida's loop (0x080D6978) has a third head and a longer tail:
 *
 *   hd: ldr rX, [rP, #24] ; cmp rX, #0 ; bge +0 ; b skip   (life < 0)
 *   skip: ... ; cmp rC, rB ; beq +0 ; b hd
 *
 * The slot 6 summon profile spent ~10K interpreted instructions a frame
 * there. The ROM has ~30 copies with different registers, so the shape is
 * decoded from the ROM the first time each "ldr rX, [rP, #24]" is reached
 * and cached by address. A dead particle's 10 to 12 instructions then run
 * natively; a live one, the loop's last pass or anything unusual goes back
 * to the interpreter.
 *
 * Exact like gs_native.h, but for Thumb code in ROM: every instruction costs
 * 1 + S16, the load takes GBAFastLoad32's wait through the prefetch-buffer
 * stall (GBAMemoryStall, copied below), the two taken branches cost
 * 2 + N16 + S16 each and reset lastPrefetchedPc, and a pass only runs when
 * it ends before the next event.
 */
#include <mgba/internal/arm/isa-inlines.h>
#include <mgba/internal/gba/gba.h>
#include <mgba/internal/gba/memory.h>

#include <string.h>

#include "gs_rom.h"
#include "gs_sig.h"

int gsRomGame = GS_GAME_OTHER;
uint32_t gsRomOffset[GS_ROM_SEGMENTS];
const void* gsRomKey;

// Perf builds: natmask.on (hex, read at each check start, video.c) turns
// single Thumb natives off, by their GS_NAT_GATE index, to bisect.
#ifdef GS_PERF_LOG
uint32_t gsNatMask = ~0u;
#define GS_NAT_GATE(K) \
	if (!((gsNatMask >> (K)) & 1)) { \
		return false; \
	}
#else
#define GS_NAT_GATE(K)
#endif

// Called on every reset (gba.c), before the hook tables are marked (arm.c).
void gsRomSetGame(int game) {
	static const int32_t reloaded1[GS_ROM_SEGMENTS] = { 0, -0x20, 0x800, 0xF8C, 0xF8C, 0xF8C, 0xF6C, -0x4000, -0x3800 };
	static const int32_t english[GS_ROM_SEGMENTS] = { 0, -0x60, 0x800, 0xFF0, 0xFE8, 0xFE4, 0xFC4, -0x4018, -0x3800 };
	static uintptr_t resets;
	int i;
	gsRomGame = game;
	gsRomKey = (const void*) ++resets;
	for (i = 0; i < GS_ROM_SEGMENTS; ++i) {
		gsRomOffset[i] = game == GS_GAME_RELOADED1 ? (uint32_t) reloaded1[i] : game == GS_GAME_ENGLISH ? (uint32_t) english[i] : 0;
	}
}

#ifdef GS_NO_BLEND_HLE
bool gsHleParticleEnabled = false;
#else
bool gsHleParticleEnabled = true;
#endif
unsigned gsParticleSkips = 0;

extern bool gsPlainBranches(struct ARMCore* cpu);

enum {
	GS_PL_UNKNOWN = 0,
	GS_PL_NONE,
	GS_PL_LE0, // ble on life <= 0
	GS_PL_NEG1, // beq on life == -1
	GS_PL_LT0, // bge +0 ; b on life < 0
};

struct GsParticleLoop {
	uint32_t entry; // address of the ldr
	uint8_t kind;
	uint8_t rX, rP, rK, rA, rB, rC, rCmpN, rCmpM, rAddM, rLslD, rLslM, lsl;
	uint8_t imm;
	bool tailB; // the skip ends in beq +0 ; b hd
};

#define GS_PL_CACHE 256
static struct GsParticleLoop gsPlCache[GS_PL_CACHE];

static bool _romHalf(struct GBA* gba, uint32_t address, uint16_t* op) {
	uint32_t region = address >> BASE_OFFSET;
	if (region < GBA_REGION_ROM0 || region > GBA_REGION_ROM2_EX || (address & (GBA_SIZE_ROM0 - 2)) >= gba->memory.romSize) {
		return false;
	}
	LOAD_16(*op, address & (GBA_SIZE_ROM0 - 2), gba->memory.rom);
	return true;
}

// `n` ROM halfwords from `address` (in bounds) have the signature `hash`
// (gs_sig.h).
static bool _romSig(struct GBA* gba, uint32_t address, int n, uint32_t hash) {
	uint32_t h = GS_SIG_SEED;
	int i;
	for (i = 0; i < n; ++i) {
		uint16_t op;
		if (!_romHalf(gba, address + i * 2, &op)) {
			return false;
		}
		h = gsSigStep(h, op);
	}
	return h == hash;
}

static uint32_t _branchTarget(uint32_t address, uint16_t op) {
	return address + 4 + ((int32_t) (int8_t) op << 1);
}

// Unconditional b (format 18).
static uint32_t _bTarget(uint32_t address, uint16_t op) {
	return address + 4 + ((int32_t) (int16_t) (op << 5) >> 4);
}

// Decodes the skip block at `skip` looping back to `hd` into `l`.
static bool _decodeSkip(struct GBA* gba, struct GsParticleLoop* l, uint32_t skip, uint32_t hd) {
	uint16_t s[8];
	int i;
	for (i = 0; i < 7; ++i) {
		if (!_romHalf(gba, skip + i * 2, &s[i])) {
			return false;
		}
	}
	if ((s[0] & 0xF8FF) != 0x2001 || (s[1] & 0xF800) != 0x2000 || (s[2] & 0xFF00) != 0x4400 ||
	    (s[3] & 0xF800) != 0x0000 || s[4] != (0x301C | (l->rP << 8)) || (s[5] & 0xFF00) != 0x4500) {
		return false;
	}
	if ((s[6] & 0xFF00) == 0xD100 && _branchTarget(skip + 12, s[6]) == hd) {
		l->tailB = false;
	} else if (s[6] == 0xD000 && _romHalf(gba, skip + 14, &s[7]) && (s[7] & 0xF800) == 0xE000 &&
	           _bTarget(skip + 14, s[7]) == hd) {
		l->tailB = true;
	} else {
		return false;
	}
	l->rA = (s[0] >> 8) & 7;
	l->rB = (s[1] >> 8) & 7;
	l->imm = s[1] & 0xFF;
	l->rC = (s[2] & 7) | ((s[2] >> 4) & 8);
	l->rAddM = (s[2] >> 3) & 15;
	l->lsl = (s[3] >> 6) & 31;
	l->rLslM = (s[3] >> 3) & 7;
	l->rLslD = s[3] & 7;
	l->rCmpN = (s[5] & 7) | ((s[5] >> 4) & 8);
	l->rCmpM = (s[5] >> 3) & 15;
	// No PC operands (and no SP counter, to stay clear of stack games).
	return l->rC < 13 && l->rAddM < 13 && l->rCmpN < 13 && l->rCmpM < 13;
}

static void _decode(struct GBA* gba, struct GsParticleLoop* l, uint32_t entry) {
	l->entry = entry;
	l->kind = GS_PL_NONE;
	uint16_t ld;
	if (!_romHalf(gba, entry, &ld) || (ld & 0xFFC0) != 0x6980) {
		return;
	}
	l->rX = ld & 7;
	l->rP = (ld >> 3) & 7;
	uint16_t h[4];
	int i;
	for (i = 0; i < 3; ++i) {
		if (!_romHalf(gba, entry + 2 + i * 2, &h[i])) {
			return;
		}
	}
	// ldr ; cmp rX, #0 ; ble skip
	if (h[0] == (0x2800 | (l->rX << 8)) && (h[1] & 0xFF00) == 0xDD00) {
		if (_decodeSkip(gba, l, _branchTarget(entry + 4, h[1]), entry)) {
			l->kind = GS_PL_LE0;
		}
		return;
	}
	// ldr ; cmp rX, #0 ; bge +0 ; b skip
	if (h[0] == (0x2800 | (l->rX << 8)) && h[1] == 0xDA00 && (h[2] & 0xF800) == 0xE000) {
		if (_decodeSkip(gba, l, _bTarget(entry + 6, h[2]), entry)) {
			l->kind = GS_PL_LT0;
		}
		return;
	}
	// movs rK, #1 ; ldr ; negs rK, rK ; cmp rX, rK ; beq skip
	if (!_romHalf(gba, entry - 2, &h[3]) || (h[3] & 0xF8FF) != 0x2001) {
		return;
	}
	l->rK = (h[3] >> 8) & 7;
	if (l->rK == l->rX || l->rK == l->rP || h[0] != (0x4240 | (l->rK << 3) | l->rK) ||
	    h[1] != (0x4280 | (l->rK << 3) | l->rX) || (h[2] & 0xFF00) != 0xD000) {
		return;
	}
	if (_decodeSkip(gba, l, _branchTarget(entry + 6, h[2]), entry - 2)) {
		l->kind = GS_PL_NEG1;
	}
}

// GBAMemoryStall (memory.c) for a load at `pc` (the executing instruction's
// address + 4) with prefetch on, from `*last` (lastPrefetchedPc).
static int32_t _stall(struct ARMCore* cpu, struct GBAMemory* memory, uint32_t pc, int32_t wait, uint32_t* last) {
	if (memory->activeRegion < GBA_REGION_ROM0 || !memory->prefetch) {
		return wait;
	}
	int32_t previousLoads = 0;
	uint32_t dist = *last - pc;
	int32_t maxLoads = 8;
	if (dist < 16) {
		previousLoads = dist >> 1;
		maxLoads -= previousLoads;
	}
	int32_t s = cpu->memory.activeSeqCycles16;
	int32_t stall = s + 1;
	int32_t loads = 1;
	while (stall < wait && loads < maxLoads) {
		stall += s;
		++loads;
	}
	*last = pc + WORD_SIZE_THUMB * (loads + previousLoads - 1);
	if (stall > wait) {
		wait = stall;
	}
	wait -= cpu->memory.activeNonseqCycles16 - s;
	wait -= stall;
	return wait;
}

struct GsPlState {
	uint32_t r[16];
	bool n, z, c, v;
};

// One dead particle from the ldr back to it; false (state untouched) if the
// particle is live, the loop ends here or the load isn't plain RAM.
static bool _pass(const struct GsParticleLoop* l, struct GsPlState* s, int32_t* cost, struct ARMCore* cpu,
                  struct GBAMemory* memory, uint32_t* last) {
	uint32_t address = s->r[l->rP] + 24;
	if (((address >> BASE_OFFSET) - GBA_REGION_EWRAM) > 1) {
		return false;
	}
	uint32_t life;
	int32_t wait = 2;
	if ((address >> BASE_OFFSET) == GBA_REGION_IWRAM) {
		LOAD_32(life, address & (GBA_SIZE_IWRAM - 4), memory->iwram);
	} else {
		LOAD_32(life, address & (GBA_SIZE_EWRAM - 4), memory->wram);
		wait += memory->waitstatesNonseq32[GBA_REGION_EWRAM];
	}
	life = ROR(life, (address & 3) << 3);
	struct GsPlState t = *s;
	t.r[l->rX] = life;
	if (l->kind == GS_PL_LE0) {
		if ((int32_t) life > 0) {
			return false;
		}
	} else if (l->kind == GS_PL_LT0) {
		if ((int32_t) life >= 0) {
			return false;
		}
	} else {
		t.r[l->rK] = -t.r[l->rK];
		if (life != t.r[l->rK]) {
			return false;
		}
	}
	t.r[l->rA] = 1;
	t.r[l->rB] = l->imm;
	t.r[l->rC] += t.r[l->rAddM];
	t.r[l->rLslD] = t.r[l->rLslM] << l->lsl;
	t.r[l->rP] += 28;
	uint32_t a = t.r[l->rCmpN];
	uint32_t b = t.r[l->rCmpM];
	uint32_t d = a - b;
	if (!d) {
		return false; // bne falls through: the loop's last pass
	}
	t.n = d >> 31;
	t.z = false;
	t.c = a >= b;
	t.v = ((a ^ b) & (a ^ d)) >> 31;
	int32_t p = 1 + cpu->memory.activeSeqCycles16;
	int32_t branch = 2 + cpu->memory.activeNonseqCycles16 + cpu->memory.activeSeqCycles16;
	int32_t c = 10 * p + 2 * branch + cpu->memory.activeNonseqCycles16 - cpu->memory.activeSeqCycles16;
	if (l->kind == GS_PL_NEG1) {
		// negs and the loop head's movs rK, #1 (N and Z clear).
		c += 2 * p;
		t.r[l->rK] = 1;
		t.n = false;
	}
	if (l->kind == GS_PL_LT0) {
		c += p; // the bge falls through to the b
	}
	if (l->tailB) {
		c += p; // the beq falls through to the b
	}
	c += _stall(cpu, memory, l->entry + 4, wait, last);
	*last = 0; // the taken branches
	*cost = c;
	*s = t;
	return true;
}

__attribute__((noinline)) bool gsTryParticleJump(struct ARMCore* cpu) {
	GS_NAT_GATE(0);
	struct GBA* gba = (struct GBA*) cpu->master;
	uint32_t entry = cpu->gprs[ARM_PC] - WORD_SIZE_THUMB;
	struct GsParticleLoop* l = &gsPlCache[(entry >> 1) & (GS_PL_CACHE - 1)];
	if (l->entry != entry || l->kind == GS_PL_UNKNOWN) {
		if (!gsHleParticleEnabled || (entry >> BASE_OFFSET) < GBA_REGION_ROM0) {
			return false;
		}
		_decode(gba, l, entry);
	}
	if (l->kind == GS_PL_NONE || !gsHleParticleEnabled || cpu->memory.load32 != GBALoad32 ||
	    gba->memory.activeRegion < GBA_REGION_ROM0 || !gsPlainBranches(cpu)) {
		return false;
	}
	struct GsPlState s;
	memcpy(s.r, cpu->gprs, sizeof(s.r));
	s.n = cpu->cpsr.n;
	s.z = cpu->cpsr.z;
	s.c = cpu->cpsr.c;
	s.v = cpu->cpsr.v;
	uint32_t last = gba->memory.lastPrefetchedPc;
	int32_t cycles = cpu->cycles;
	unsigned passes = 0;
	while (true) {
		struct GsPlState t = s;
		uint32_t tLast = last;
		int32_t cost;
		if (!_pass(l, &t, &cost, cpu, &gba->memory, &tLast) || cycles + cost > cpu->nextEvent) {
			break;
		}
		s = t;
		last = tLast;
		cycles += cost;
		++passes;
	}
	if (!passes) {
		return false;
	}
	memcpy(cpu->gprs, s.r, 15 * sizeof(s.r[0]));
	cpu->cpsr.n = s.n;
	cpu->cpsr.z = s.z;
	cpu->cpsr.c = s.c;
	cpu->cpsr.v = s.v;
	cpu->cycles = cycles;
	// Refill at the ldr as the bne (and, for the -1 loops, the movs) would.
	cpu->gprs[ARM_PC] = entry;
	ThumbWritePC(cpu);
	gba->lastJump = l->kind == GS_PL_NEG1 ? entry - 2 : entry;
	gsParticleSkips += passes;
	return true;
}

/* Nereida's particle loop (0x080D6978-0x080D6AB6), live particles too.
 * A live particle calls out twice, to `r8 % 3` (bl 0x080022FC, ARM code in
 * IWRAM) and to the draw function (bl 0x08007354, `bx r4`); the Thumb code
 * between those calls runs here in chunks that each end on a taken branch:
 *   head  (0x080D6978): life < 0 -> skip to the next particle; else up to
 *                       the bl to the modulo.
 *   live  (0x080D6988, back from the modulo): the size (2-10 px) and the
 *                       draw arguments, up to the bl to the draw function.
 *   drawn (0x080D6A40, back from drawing): move the particle (x += vx,
 *                       y += vy, both * 62/64, age++), next particle.
 * Same costs as the dead passes above: 1 + S16 per instruction, N16 - S16
 * plus GBAFastLoad/Store's wait through the prefetch stall for RAM, region
 * wait + 2 for ROM data, 2 + N16 + S16 more for a taken branch (which also
 * clears lastPrefetchedPc). A chunk runs on a copy of the registers with its
 * stores logged; it is kept only when it ends by the next event, otherwise
 * the stores are undone and the interpreter takes it from the chunk start.
 * The ROM bytes are checked once (checksum of the loop and its literals).
 */
#define GS_NER_HEAD 0x080D6978u
#define GS_NER_LIVE 0x080D6988u
#define GS_NER_DRAWN 0x080D6A40u
#define GS_NER_END 0x080D6AB8u
#define GS_NER_MOD 0x080022FCu
#define GS_NER_DRAW 0x08007354u
#define GS_NER_SUM 0xAA3201F1u

unsigned gsNereidaChunks = 0;
unsigned gsNereidaSteps = 0;

struct GsNer {
	struct ARMCore* cpu;
	struct GBAMemory* mem;
	uint32_t r[16];
	bool n, z, c, v;
	int32_t cycles;
	uint32_t last; // lastPrefetchedPc
	uint32_t pc; // where the chunk ended
	int32_t p, branch, ns;
	bool fail;
	int undo;
	uint32_t undoAddr[8];
	uint32_t undoVal[8];
	// The last instruction run was a taken branch; the last branch target
	// (gba->lastJump), 0 for none yet.
	bool taken;
	uint32_t jump;
};

static bool _nerCodeOk(struct GBA* gba) {
	static const void* checkedRom;
	static bool ok;
	if (checkedRom == gsRomKey) {
		return ok;
	}
	checkedRom = gsRomKey;
	ok = false;
	if (gba->memory.romSize < 0x0D6BB0) {
		return false;
	}
	const uint8_t* rom = (const uint8_t*) gba->memory.rom;
	uint32_t h = 0;
	uint32_t i;
	for (i = 0x0D6978; i < 0x0D6ABA; ++i) {
		h = h * 31 + rom[i];
	}
	for (i = 0x0D6BA4; i < 0x0D6BB0; ++i) {
		h = h * 31 + rom[i];
	}
	ok = h == GS_NER_SUM;
	return ok;
}

static inline void _nAlu(struct GsNer* s) {
	s->cycles += s->p;
}

static inline bool _nBranch(struct GsNer* s, bool taken) {
	s->cycles += s->p;
	if (taken) {
		s->cycles += s->branch;
		s->last = 0;
	}
	return taken;
}

static inline bool _nLe(struct GsNer* s) {
	return s->z || s->n != s->v;
}

static inline bool _nGt(struct GsNer* s) {
	return !s->z && s->n == s->v;
}

static inline bool _nGe(struct GsNer* s) {
	return s->n == s->v;
}

static inline uint32_t _nSub(struct GsNer* s, uint32_t m, uint32_t n) {
	uint32_t d = m - n;
	s->n = d >> 31;
	s->z = !d;
	s->c = m >= n;
	s->v = ((m ^ n) & (m ^ d)) >> 31;
	_nAlu(s);
	return d;
}

static inline uint32_t _nAdd(struct GsNer* s, uint32_t m, uint32_t n) {
	uint32_t d = m + n;
	s->n = d >> 31;
	s->z = !d;
	s->c = d < m;
	s->v = (~(m ^ n) & (m ^ d)) >> 31;
	_nAlu(s);
	return d;
}

// movs rd, #imm / ands / shifts: N and Z (shifts set C first).
static inline uint32_t _nNz(struct GsNer* s, uint32_t d) {
	s->n = d >> 31;
	s->z = !d;
	_nAlu(s);
	return d;
}

static inline uint32_t _nLsl(struct GsNer* s, uint32_t m, int imm) {
	s->c = (m >> (32 - imm)) & 1;
	return _nNz(s, m << imm);
}

static inline uint32_t _nAsr(struct GsNer* s, uint32_t m, int imm) {
	s->c = (m >> (imm - 1)) & 1;
	return _nNz(s, (uint32_t) ((int32_t) m >> imm));
}

// RAM access cost through the prefetch stall, for the instruction at `insn`.
static inline void _nRamWait(struct GsNer* s, uint32_t address, uint32_t insn, int32_t wait, bool word) {
	if ((address >> BASE_OFFSET) == GBA_REGION_EWRAM) {
		wait += word ? s->mem->waitstatesNonseq32[GBA_REGION_EWRAM] : s->mem->waitstatesNonseq16[GBA_REGION_EWRAM];
	}
	s->cycles += s->p + s->ns + _stall(s->cpu, s->mem, insn + 4, wait, &s->last);
}

static inline uint8_t* _nRam(struct GsNer* s, uint32_t address) {
	if ((address >> BASE_OFFSET) == GBA_REGION_IWRAM) {
		return (uint8_t*) s->mem->iwram + (address & (GBA_SIZE_IWRAM - 1));
	}
	return (uint8_t*) s->mem->wram + (address & (GBA_SIZE_EWRAM - 1));
}

static uint32_t _nLoad32(struct GsNer* s, uint32_t address, uint32_t insn) {
	if (((address >> BASE_OFFSET) - GBA_REGION_EWRAM) > 1 || (address & 3)) {
		s->fail = true;
		return 0;
	}
	_nRamWait(s, address, insn, 2, true);
	uint32_t value;
	LOAD_32(value, 0, _nRam(s, address));
	return value;
}

static uint32_t _nLoad16s(struct GsNer* s, uint32_t address, uint32_t insn) {
	if (((address >> BASE_OFFSET) - GBA_REGION_EWRAM) > 1 || (address & 1)) {
		s->fail = true;
		return 0;
	}
	_nRamWait(s, address, insn, 2, false);
	uint16_t value;
	LOAD_16(value, 0, _nRam(s, address));
	return (uint32_t) (int32_t) (int16_t) value;
}

static void _nStore32(struct GsNer* s, uint32_t address, uint32_t value, uint32_t insn) {
	if (((address >> BASE_OFFSET) - GBA_REGION_EWRAM) > 1 || (address & 3) || s->undo == 8) {
		s->fail = true;
		return;
	}
	_nRamWait(s, address, insn, 1, true);
	uint8_t* p = _nRam(s, address);
	s->undoAddr[s->undo] = address;
	LOAD_32(s->undoVal[s->undo], 0, p);
	++s->undo;
	STORE_32(value, 0, p);
}

static uint32_t _nRom32(struct GsNer* s, uint32_t address) {
	uint32_t region = address >> BASE_OFFSET;
	if (region < GBA_REGION_ROM0 || region > GBA_REGION_ROM2_EX || (address & 3) ||
	    (address & (GBA_SIZE_ROM0 - 4)) >= s->mem->romSize) {
		s->fail = true;
		return 0;
	}
	s->cycles += s->p + s->ns + s->mem->waitstatesNonseq32[region] + 2;
	uint32_t value;
	LOAD_32(value, address & (GBA_SIZE_ROM0 - 4), s->mem->rom);
	return value;
}

static uint32_t _nRom16(struct GsNer* s, uint32_t address) {
	uint32_t region = address >> BASE_OFFSET;
	if (region < GBA_REGION_ROM0 || region > GBA_REGION_ROM2 || (address & 1) ||
	    (address & (GBA_SIZE_ROM0 - 2)) >= s->mem->romSize) {
		s->fail = true;
		return 0;
	}
	s->cycles += s->p + s->ns + s->mem->waitstatesNonseq16[region] + 2;
	uint16_t value;
	LOAD_16(value, address & (GBA_SIZE_ROM0 - 2), s->mem->rom);
	return value;
}

// bl (two halves) from the instruction at `insn` to `target`.
static void _nBl(struct GsNer* s, uint32_t insn, uint32_t target) {
	_nAlu(s);
	s->r[ARM_LR] = insn + 5;
	_nBranch(s, true);
	s->pc = target;
}

// 0x080D6AA8: movs r2, #1; movs r3, #128; add r8, r2; lsls r3, r3, #3;
// adds r5, #28; cmp r8, r3; beq end; b head.
static void _nerNext(struct GsNer* s) {
	uint32_t* r = s->r;
	r[2] = _nNz(s, 1);
	r[3] = _nNz(s, 128);
	r[8] += r[2];
	_nAlu(s);
	r[3] = _nLsl(s, r[3], 3);
	r[5] = _nAdd(s, r[5], 28);
	_nSub(s, r[8], r[3]);
	if (_nBranch(s, s->z)) {
		s->pc = GS_NER_END;
		return;
	}
	_nBranch(s, true);
	s->pc = GS_NER_HEAD;
}

static void _nerHead(struct GsNer* s) {
	uint32_t* r = s->r;
	// ldr r3, [r5, #24]; cmp r3, #0; bge +0; b next
	r[3] = _nLoad32(s, r[5] + 24, 0x080D6978);
	_nSub(s, r[3], 0);
	if (!_nBranch(s, _nGe(s))) {
		_nBranch(s, true);
		_nerNext(s);
		return;
	}
	// mov r0, r8; movs r1, #3; bl r8 % 3
	r[0] = r[8];
	_nAlu(s);
	r[1] = _nNz(s, 3);
	_nBl(s, 0x080D6984, GS_NER_MOD);
}

static void _nerLive(struct GsNer* s) {
	uint32_t* r = s->r;
	// ldr r3, [r5, #16]; adds r4, r0, #2; cmp r3, #0; ble; adds r4, #2
	r[3] = _nLoad32(s, r[5] + 16, 0x080D6988);
	r[4] = _nAdd(s, r[0], 2);
	_nSub(s, r[3], 0);
	if (!_nBranch(s, _nLe(s))) {
		r[4] = _nAdd(s, r[4], 2);
	}
	// mov r7, r9; cmp r7, #68; ble; cmp r4, #5; bgt; movs r4, #6
	r[7] = r[9];
	_nAlu(s);
	_nSub(s, r[7], 68);
	if (!_nBranch(s, _nLe(s))) {
		_nSub(s, r[4], 5);
		if (!_nBranch(s, _nGt(s))) {
			r[4] = _nNz(s, 6);
		}
	}
	// mov r0, r9; cmp r0, #70; ble; cmp r4, #6; bgt; movs r4, #7; b
	r[0] = r[9];
	_nAlu(s);
	_nSub(s, r[0], 70);
	if (!_nBranch(s, _nLe(s))) {
		_nSub(s, r[4], 6);
		if (!_nBranch(s, _nGt(s))) {
			r[4] = _nNz(s, 7);
			_nBranch(s, true);
		}
	}
	// mov r1, r9; cmp r1, #72; ble; cmp r4, #7; bgt; movs r4, #8
	r[1] = r[9];
	_nAlu(s);
	_nSub(s, r[1], 72);
	if (!_nBranch(s, _nLe(s))) {
		_nSub(s, r[4], 7);
		if (!_nBranch(s, _nGt(s))) {
			r[4] = _nNz(s, 8);
		}
	}
	// mov r2, r9; cmp r2, #74; ble; cmp r4, #8; bgt; movs r4, #9
	r[2] = r[9];
	_nAlu(s);
	_nSub(s, r[2], 74);
	if (!_nBranch(s, _nLe(s))) {
		_nSub(s, r[4], 8);
		if (!_nBranch(s, _nGt(s))) {
			r[4] = _nNz(s, 9);
		}
	}
	// mov r7, r9; cmp r7, #76; ble; movs r4, #10
	r[7] = r[9];
	_nAlu(s);
	_nSub(s, r[7], 76);
	if (!_nBranch(s, _nLe(s))) {
		r[4] = _nNz(s, 10);
	}
	// movs r6, #4; cmp r3, #0; bgt; movs r6, #0
	r[6] = _nNz(s, 4);
	_nSub(s, r[3], 0);
	if (!_nBranch(s, _nGt(s))) {
		r[6] = _nNz(s, 0);
	}
	// lsls r0, r4, #1; ldr r2, =sizes; subs r3, r0, #2; ldrh r1, [r2, r3]
	r[0] = _nLsl(s, r[4], 1);
	r[2] = _nRom32(s, 0x080D6BA4);
	r[3] = _nSub(s, r[0], 2);
	r[1] = _nRom16(s, r[2] + r[3]);
	// ldr r2, [sp, #40]; adds r1, r2, r1; movs r3, #2; ldrsh r2, [r5, r3]
	r[2] = _nLoad32(s, r[13] + 40, 0x080D6A1C);
	r[1] = _nAdd(s, r[2], r[1]);
	r[3] = _nNz(s, 2);
	r[2] = _nLoad16s(s, r[5] + r[3], 0x080D6A22);
	// lsrs r3, r4, #31; adds r3, r4, r3; asrs r3, r3, #1; subs r2, r2, r3
	s->c = (r[4] >> 30) & 1;
	r[3] = _nNz(s, r[4] >> 31);
	r[3] = _nAdd(s, r[4], r[3]);
	r[3] = _nAsr(s, r[3], 1);
	r[2] = _nSub(s, r[2], r[3]);
	// movs r7, #6; ldrsh r3, [r5, r7]; str r0, [sp, #4]; str r4, [sp]
	r[7] = _nNz(s, 6);
	r[3] = _nLoad16s(s, r[5] + r[7], 0x080D6A2E);
	_nStore32(s, r[13] + 4, r[0], 0x080D6A30);
	_nStore32(s, r[13], r[4], 0x080D6A32);
	// ldr r0, [sp, #36]; subs r3, r3, r4; ldr r4, [r6, r0]; ldr r0, [sp, #48]
	r[0] = _nLoad32(s, r[13] + 36, 0x080D6A34);
	r[3] = _nSub(s, r[3], r[4]);
	r[4] = _nLoad32(s, r[6] + r[0], 0x080D6A38);
	r[0] = _nLoad32(s, r[13] + 48, 0x080D6A3A);
	_nBl(s, 0x080D6A3C, GS_NER_DRAW);
}

// lsls t, v, #5; subs t, t, v; lsls t, t, #1; cmp t, #0; bge; adds t, #63
// (the caller's asrs #6 makes it v * 62 / 64, rounded toward zero).
static uint32_t _nerDamp(struct GsNer* s, uint32_t v) {
	uint32_t t = _nLsl(s, v, 5);
	t = _nSub(s, t, v);
	t = _nLsl(s, t, 1);
	_nSub(s, t, 0);
	if (!_nBranch(s, _nGe(s))) {
		t = _nAdd(s, t, 63);
	}
	return t;
}

static void _nerDrawn(struct GsNer* s) {
	uint32_t* r = s->r;
	// x += vx; y += vy
	r[3] = _nLoad32(s, r[5], 0x080D6A40);
	r[2] = _nLoad32(s, r[5] + 12, 0x080D6A42);
	r[3] = _nAdd(s, r[3], r[2]);
	_nStore32(s, r[5], r[3], 0x080D6A46);
	r[1] = _nLoad32(s, r[5] + 16, 0x080D6A48);
	r[3] = _nLoad32(s, r[5] + 4, 0x080D6A4A);
	r[2] = r[9];
	_nAlu(s);
	r[3] = _nAdd(s, r[3], r[1]);
	_nStore32(s, r[5] + 4, r[3], 0x080D6A50);
	// vy += gravity: a constant after iteration 80, else a table by r8 & 3
	_nSub(s, r[2], 80);
	if (!_nBranch(s, _nLe(s))) {
		r[7] = _nRom32(s, 0x080D6BA8);
		r[3] = _nAdd(s, r[1], r[7]);
		_nBranch(s, true);
	} else {
		r[2] = _nNz(s, 3);
		r[0] = r[8];
		_nAlu(s);
		r[3] = _nRom32(s, 0x080D6BAC);
		r[2] = _nNz(s, r[2] & r[0]);
		r[2] = _nLsl(s, r[2], 2);
		r[3] = _nRom32(s, r[3] + r[2]);
		r[3] = _nAdd(s, r[1], r[3]);
	}
	_nStore32(s, r[5] + 16, r[3], 0x080D6A6A);
	// vx = vx * 62 / 64
	r[2] = _nLoad32(s, r[5] + 12, 0x080D6A6C);
	r[3] = _nerDamp(s, r[2]);
	r[2] = _nLoad32(s, r[5] + 16, 0x080D6A7A);
	r[3] = _nAsr(s, r[3], 6);
	_nStore32(s, r[5] + 12, r[3], 0x080D6A7E);
	// vy = vy * 62 / 64 (into r2, through r3)
	r[3] = _nLsl(s, r[2], 5);
	r[3] = _nSub(s, r[3], r[2]);
	r[2] = _nLsl(s, r[3], 1);
	_nSub(s, r[2], 0);
	if (!_nBranch(s, _nGe(s))) {
		r[2] = _nAdd(s, r[2], 63);
	}
	// age++; dead once falling below y 104
	r[3] = _nLoad32(s, r[5] + 24, 0x080D6A8C);
	r[2] = _nAsr(s, r[2], 6);
	r[3] = _nAdd(s, r[3], 1);
	_nStore32(s, r[5] + 16, r[2], 0x080D6A92);
	_nStore32(s, r[5] + 24, r[3], 0x080D6A94);
	_nSub(s, r[2], 0);
	if (!_nBranch(s, _nLe(s))) {
		r[1] = _nNz(s, 6);
		r[3] = _nLoad16s(s, r[5] + r[1], 0x080D6A9C);
		_nSub(s, r[3], 104);
		if (!_nBranch(s, _nLe(s))) {
			r[3] = _nNz(s, 1);
			r[3] = _nSub(s, 0, r[3]);
			_nStore32(s, r[5] + 24, r[3], 0x080D6AA6);
		}
	}
	_nerNext(s);
}

/* Single instructions of the loop, for when a chunk doesn't end by the next
 * event: the same work and costs as the chunks above, one instruction at a
 * time from wherever the loop is, so a run goes on up to the event itself
 * and the next one picks up right there. Returns false, with nothing done,
 * when the instruction would need a non-RAM (or misaligned) access or isn't
 * part of the loop (the literal pool); the interpreter takes it then. */
static bool _nerStep(struct GsNer* s) {
	uint32_t* r = s->r;
	uint32_t pc = s->pc;
	uint32_t next = pc + WORD_SIZE_THUMB;
	uint32_t v;
	s->fail = false;
	s->undo = 0;
	s->taken = false;
#define GS_NER_TAKEN(TARGET) \
	do { \
		next = (TARGET); \
		s->taken = true; \
		s->jump = next; \
	} while (0)
#define GS_NER_BRANCH(COND, TARGET) \
	if (_nBranch(s, (COND))) { \
		GS_NER_TAKEN(TARGET); \
	}
#define GS_NER_LOAD(REG, LOAD) \
	v = (LOAD); \
	if (s->fail) { \
		return false; \
	} \
	r[REG] = v
#define GS_NER_STORE(ADDRESS, VALUE) \
	_nStore32(s, (ADDRESS), (VALUE), pc); \
	if (s->fail) { \
		return false; \
	}
	switch (pc) {
	// head
	case 0x080D6978: GS_NER_LOAD(3, _nLoad32(s, r[5] + 24, pc)); break; // ldr r3, [r5, #24]
	case 0x080D697A: _nSub(s, r[3], 0); break; // cmp r3, #0
	case 0x080D697C: GS_NER_BRANCH(_nGe(s), 0x080D6980); break; // bge
	case 0x080D697E: GS_NER_BRANCH(true, 0x080D6AA8); break; // b next
	case 0x080D6980: r[0] = r[8]; _nAlu(s); break; // mov r0, r8
	case 0x080D6982: r[1] = _nNz(s, 3); break; // movs r1, #3
	case 0x080D6984: case 0x080D6A3C: { // bl, first half: lr = pc + 4 + (hi << 12)
		uint16_t op;
		LOAD_16(op, pc & (GBA_SIZE_ROM0 - 2), s->mem->rom);
		r[ARM_LR] = pc + 4 + ((int32_t) ((uint32_t) (op & 0x7FF) << 21) >> 9);
		_nAlu(s);
		break;
	}
	case 0x080D6986: case 0x080D6A3E: { // bl, second half: pc = lr + (lo << 1), lr = next | 1
		uint16_t op;
		LOAD_16(op, pc & (GBA_SIZE_ROM0 - 2), s->mem->rom);
		uint32_t target = r[ARM_LR] + ((op & 0x7FF) << 1);
		r[ARM_LR] = pc + 3;
		GS_NER_BRANCH(true, target);
		break;
	}
	// live
	case 0x080D6988: GS_NER_LOAD(3, _nLoad32(s, r[5] + 16, pc)); break; // ldr r3, [r5, #16]
	case 0x080D698A: r[4] = _nAdd(s, r[0], 2); break; // adds r4, r0, #2
	case 0x080D698C: _nSub(s, r[3], 0); break; // cmp r3, #0
	case 0x080D698E: GS_NER_BRANCH(_nLe(s), 0x080D6992); break; // ble
	case 0x080D6990: r[4] = _nAdd(s, r[4], 2); break; // adds r4, #2
	case 0x080D6992: r[7] = r[9]; _nAlu(s); break; // mov r7, r9
	case 0x080D6994: _nSub(s, r[7], 68); break; // cmp r7, #68
	case 0x080D6996: GS_NER_BRANCH(_nLe(s), 0x080D699E); break; // ble
	case 0x080D6998: _nSub(s, r[4], 5); break; // cmp r4, #5
	case 0x080D699A: GS_NER_BRANCH(_nGt(s), 0x080D699E); break; // bgt
	case 0x080D699C: r[4] = _nNz(s, 6); break; // movs r4, #6
	case 0x080D699E: r[0] = r[9]; _nAlu(s); break; // mov r0, r9
	case 0x080D69A0: _nSub(s, r[0], 70); break; // cmp r0, #70
	case 0x080D69A2: GS_NER_BRANCH(_nLe(s), 0x080D69EC); break; // ble
	case 0x080D69A4: _nSub(s, r[4], 6); break; // cmp r4, #6
	case 0x080D69A6: GS_NER_BRANCH(_nGt(s), 0x080D69EC); break; // bgt
	case 0x080D69A8: r[4] = _nNz(s, 7); break; // movs r4, #7
	case 0x080D69AA: GS_NER_BRANCH(true, 0x080D69EC); break; // b
	case 0x080D69EC: r[1] = r[9]; _nAlu(s); break; // mov r1, r9
	case 0x080D69EE: _nSub(s, r[1], 72); break; // cmp r1, #72
	case 0x080D69F0: GS_NER_BRANCH(_nLe(s), 0x080D69F8); break; // ble
	case 0x080D69F2: _nSub(s, r[4], 7); break; // cmp r4, #7
	case 0x080D69F4: GS_NER_BRANCH(_nGt(s), 0x080D69F8); break; // bgt
	case 0x080D69F6: r[4] = _nNz(s, 8); break; // movs r4, #8
	case 0x080D69F8: r[2] = r[9]; _nAlu(s); break; // mov r2, r9
	case 0x080D69FA: _nSub(s, r[2], 74); break; // cmp r2, #74
	case 0x080D69FC: GS_NER_BRANCH(_nLe(s), 0x080D6A04); break; // ble
	case 0x080D69FE: _nSub(s, r[4], 8); break; // cmp r4, #8
	case 0x080D6A00: GS_NER_BRANCH(_nGt(s), 0x080D6A04); break; // bgt
	case 0x080D6A02: r[4] = _nNz(s, 9); break; // movs r4, #9
	case 0x080D6A04: r[7] = r[9]; _nAlu(s); break; // mov r7, r9
	case 0x080D6A06: _nSub(s, r[7], 76); break; // cmp r7, #76
	case 0x080D6A08: GS_NER_BRANCH(_nLe(s), 0x080D6A0C); break; // ble
	case 0x080D6A0A: r[4] = _nNz(s, 10); break; // movs r4, #10
	case 0x080D6A0C: r[6] = _nNz(s, 4); break; // movs r6, #4
	case 0x080D6A0E: _nSub(s, r[3], 0); break; // cmp r3, #0
	case 0x080D6A10: GS_NER_BRANCH(_nGt(s), 0x080D6A14); break; // bgt
	case 0x080D6A12: r[6] = _nNz(s, 0); break; // movs r6, #0
	case 0x080D6A14: r[0] = _nLsl(s, r[4], 1); break; // lsls r0, r4, #1
	case 0x080D6A16: GS_NER_LOAD(2, _nRom32(s, 0x080D6BA4)); break; // ldr r2, =sizes
	case 0x080D6A18: r[3] = _nSub(s, r[0], 2); break; // subs r3, r0, #2
	case 0x080D6A1A: GS_NER_LOAD(1, _nRom16(s, r[2] + r[3])); break; // ldrh r1, [r2, r3]
	case 0x080D6A1C: GS_NER_LOAD(2, _nLoad32(s, r[13] + 40, pc)); break; // ldr r2, [sp, #40]
	case 0x080D6A1E: r[1] = _nAdd(s, r[2], r[1]); break; // adds r1, r2, r1
	case 0x080D6A20: r[3] = _nNz(s, 2); break; // movs r3, #2
	case 0x080D6A22: GS_NER_LOAD(2, _nLoad16s(s, r[5] + r[3], pc)); break; // ldrsh r2, [r5, r3]
	case 0x080D6A24: // lsrs r3, r4, #31
		s->c = (r[4] >> 30) & 1;
		r[3] = _nNz(s, r[4] >> 31);
		break;
	case 0x080D6A26: r[3] = _nAdd(s, r[4], r[3]); break; // adds r3, r4, r3
	case 0x080D6A28: r[3] = _nAsr(s, r[3], 1); break; // asrs r3, r3, #1
	case 0x080D6A2A: r[2] = _nSub(s, r[2], r[3]); break; // subs r2, r2, r3
	case 0x080D6A2C: r[7] = _nNz(s, 6); break; // movs r7, #6
	case 0x080D6A2E: GS_NER_LOAD(3, _nLoad16s(s, r[5] + r[7], pc)); break; // ldrsh r3, [r5, r7]
	case 0x080D6A30: GS_NER_STORE(r[13] + 4, r[0]); break; // str r0, [sp, #4]
	case 0x080D6A32: GS_NER_STORE(r[13], r[4]); break; // str r4, [sp]
	case 0x080D6A34: GS_NER_LOAD(0, _nLoad32(s, r[13] + 36, pc)); break; // ldr r0, [sp, #36]
	case 0x080D6A36: r[3] = _nSub(s, r[3], r[4]); break; // subs r3, r3, r4
	case 0x080D6A38: GS_NER_LOAD(4, _nLoad32(s, r[6] + r[0], pc)); break; // ldr r4, [r6, r0]
	case 0x080D6A3A: GS_NER_LOAD(0, _nLoad32(s, r[13] + 48, pc)); break; // ldr r0, [sp, #48]
	// drawn
	case 0x080D6A40: GS_NER_LOAD(3, _nLoad32(s, r[5], pc)); break; // ldr r3, [r5]
	case 0x080D6A42: GS_NER_LOAD(2, _nLoad32(s, r[5] + 12, pc)); break; // ldr r2, [r5, #12]
	case 0x080D6A44: r[3] = _nAdd(s, r[3], r[2]); break; // adds r3, r3, r2
	case 0x080D6A46: GS_NER_STORE(r[5], r[3]); break; // str r3, [r5]
	case 0x080D6A48: GS_NER_LOAD(1, _nLoad32(s, r[5] + 16, pc)); break; // ldr r1, [r5, #16]
	case 0x080D6A4A: GS_NER_LOAD(3, _nLoad32(s, r[5] + 4, pc)); break; // ldr r3, [r5, #4]
	case 0x080D6A4C: r[2] = r[9]; _nAlu(s); break; // mov r2, r9
	case 0x080D6A4E: r[3] = _nAdd(s, r[3], r[1]); break; // adds r3, r3, r1
	case 0x080D6A50: GS_NER_STORE(r[5] + 4, r[3]); break; // str r3, [r5, #4]
	case 0x080D6A52: _nSub(s, r[2], 80); break; // cmp r2, #80
	case 0x080D6A54: GS_NER_BRANCH(_nLe(s), 0x080D6A5C); break; // ble
	case 0x080D6A56: GS_NER_LOAD(7, _nRom32(s, 0x080D6BA8)); break; // ldr r7, =gravity
	case 0x080D6A58: r[3] = _nAdd(s, r[1], r[7]); break; // adds r3, r1, r7
	case 0x080D6A5A: GS_NER_BRANCH(true, 0x080D6A6A); break; // b
	case 0x080D6A5C: r[2] = _nNz(s, 3); break; // movs r2, #3
	case 0x080D6A5E: r[0] = r[8]; _nAlu(s); break; // mov r0, r8
	case 0x080D6A60: GS_NER_LOAD(3, _nRom32(s, 0x080D6BAC)); break; // ldr r3, =table
	case 0x080D6A62: r[2] = _nNz(s, r[2] & r[0]); break; // ands r2, r0
	case 0x080D6A64: r[2] = _nLsl(s, r[2], 2); break; // lsls r2, r2, #2
	case 0x080D6A66: GS_NER_LOAD(3, _nRom32(s, r[3] + r[2])); break; // ldr r3, [r3, r2]
	case 0x080D6A68: r[3] = _nAdd(s, r[1], r[3]); break; // adds r3, r1, r3
	case 0x080D6A6A: GS_NER_STORE(r[5] + 16, r[3]); break; // str r3, [r5, #16]
	case 0x080D6A6C: GS_NER_LOAD(2, _nLoad32(s, r[5] + 12, pc)); break; // ldr r2, [r5, #12]
	case 0x080D6A6E: r[3] = _nLsl(s, r[2], 5); break; // lsls r3, r2, #5
	case 0x080D6A70: r[3] = _nSub(s, r[3], r[2]); break; // subs r3, r3, r2
	case 0x080D6A72: r[3] = _nLsl(s, r[3], 1); break; // lsls r3, r3, #1
	case 0x080D6A74: _nSub(s, r[3], 0); break; // cmp r3, #0
	case 0x080D6A76: GS_NER_BRANCH(_nGe(s), 0x080D6A7A); break; // bge
	case 0x080D6A78: r[3] = _nAdd(s, r[3], 63); break; // adds r3, #63
	case 0x080D6A7A: GS_NER_LOAD(2, _nLoad32(s, r[5] + 16, pc)); break; // ldr r2, [r5, #16]
	case 0x080D6A7C: r[3] = _nAsr(s, r[3], 6); break; // asrs r3, r3, #6
	case 0x080D6A7E: GS_NER_STORE(r[5] + 12, r[3]); break; // str r3, [r5, #12]
	case 0x080D6A80: r[3] = _nLsl(s, r[2], 5); break; // lsls r3, r2, #5
	case 0x080D6A82: r[3] = _nSub(s, r[3], r[2]); break; // subs r3, r3, r2
	case 0x080D6A84: r[2] = _nLsl(s, r[3], 1); break; // lsls r2, r3, #1
	case 0x080D6A86: _nSub(s, r[2], 0); break; // cmp r2, #0
	case 0x080D6A88: GS_NER_BRANCH(_nGe(s), 0x080D6A8C); break; // bge
	case 0x080D6A8A: r[2] = _nAdd(s, r[2], 63); break; // adds r2, #63
	case 0x080D6A8C: GS_NER_LOAD(3, _nLoad32(s, r[5] + 24, pc)); break; // ldr r3, [r5, #24]
	case 0x080D6A8E: r[2] = _nAsr(s, r[2], 6); break; // asrs r2, r2, #6
	case 0x080D6A90: r[3] = _nAdd(s, r[3], 1); break; // adds r3, #1
	case 0x080D6A92: GS_NER_STORE(r[5] + 16, r[2]); break; // str r2, [r5, #16]
	case 0x080D6A94: GS_NER_STORE(r[5] + 24, r[3]); break; // str r3, [r5, #24]
	case 0x080D6A96: _nSub(s, r[2], 0); break; // cmp r2, #0
	case 0x080D6A98: GS_NER_BRANCH(_nLe(s), 0x080D6AA8); break; // ble next
	case 0x080D6A9A: r[1] = _nNz(s, 6); break; // movs r1, #6
	case 0x080D6A9C: GS_NER_LOAD(3, _nLoad16s(s, r[5] + r[1], pc)); break; // ldrsh r3, [r5, r1]
	case 0x080D6A9E: _nSub(s, r[3], 104); break; // cmp r3, #104
	case 0x080D6AA0: GS_NER_BRANCH(_nLe(s), 0x080D6AA8); break; // ble next
	case 0x080D6AA2: r[3] = _nNz(s, 1); break; // movs r3, #1
	case 0x080D6AA4: r[3] = _nSub(s, 0, r[3]); break; // negs r3, r3
	case 0x080D6AA6: GS_NER_STORE(r[5] + 24, r[3]); break; // str r3, [r5, #24]
	// next
	case 0x080D6AA8: r[2] = _nNz(s, 1); break; // movs r2, #1
	case 0x080D6AAA: r[3] = _nNz(s, 128); break; // movs r3, #128
	case 0x080D6AAC: r[8] += r[2]; _nAlu(s); break; // add r8, r2
	case 0x080D6AAE: r[3] = _nLsl(s, r[3], 3); break; // lsls r3, r3, #3
	case 0x080D6AB0: r[5] = _nAdd(s, r[5], 28); break; // adds r5, #28
	case 0x080D6AB2: _nSub(s, r[8], r[3]); break; // cmp r8, r3
	case 0x080D6AB4: GS_NER_BRANCH(s->z, GS_NER_END); break; // beq end
	case 0x080D6AB6: GS_NER_BRANCH(true, GS_NER_HEAD); break; // b head
	default:
		return false;
	}
#undef GS_NER_TAKEN
#undef GS_NER_BRANCH
#undef GS_NER_LOAD
#undef GS_NER_STORE
	s->pc = next;
	return true;
}

static inline bool _nerInLoop(uint32_t pc) {
	return pc - GS_NER_HEAD < GS_NER_END - GS_NER_HEAD;
}

// Called (arm.c) at any Thumb PC of the loop.
__attribute__((noinline)) bool gsTryNereidaJump(struct ARMCore* cpu) {
	GS_NAT_GATE(1);
	struct GBA* gba = (struct GBA*) cpu->master;
	uint32_t pc = cpu->gprs[ARM_PC] - WORD_SIZE_THUMB;
	if (!_nerInLoop(pc)) {
		return false;
	}
	if (!gsHleParticleEnabled || cpu->memory.load32 != GBALoad32 || cpu->memory.store32 != GBAStore32 ||
	    cpu->memory.load16 != GBALoad16 || (uint32_t) gba->memory.activeRegion != (pc >> BASE_OFFSET) ||
	    !gsPlainBranches(cpu) || !_nerCodeOk(gba)) {
		return false;
	}
	struct GsNer s;
	s.cpu = cpu;
	s.mem = &gba->memory;
	memcpy(s.r, cpu->gprs, sizeof(s.r));
	s.n = cpu->cpsr.n;
	s.z = cpu->cpsr.z;
	s.c = cpu->cpsr.c;
	s.v = cpu->cpsr.v;
	s.cycles = cpu->cycles;
	s.last = gba->memory.lastPrefetchedPc;
	s.p = 1 + cpu->memory.activeSeqCycles16;
	s.branch = 2 + cpu->memory.activeNonseqCycles16 + cpu->memory.activeSeqCycles16;
	s.ns = cpu->memory.activeNonseqCycles16 - cpu->memory.activeSeqCycles16;
	s.taken = false;
	s.jump = 0;
	// Whole chunks while they end by the next event, single instructions up
	// to the event when they don't, until the loop calls out or ends.
	unsigned chunks = 0, steps = 0;
	// The longest each chunk has taken so far: a chunk that clearly won't
	// end by the event isn't tried (that would be the whole chunk run and
	// undone); single steps take it instead.
	static int32_t chunkMax[3];
	while (_nerInLoop(pc)) {
		int k = pc == GS_NER_HEAD ? 0 : pc == GS_NER_LIVE ? 1 : pc == GS_NER_DRAWN ? 2 : -1;
		if (k >= 0 && s.cycles + chunkMax[k] <= cpu->nextEvent) {
			struct GsNer t = s;
			t.fail = false;
			t.undo = 0;
			if (k == 0) {
				_nerHead(&t);
			} else if (k == 1) {
				_nerLive(&t);
			} else {
				_nerDrawn(&t);
			}
			if (!t.fail && t.cycles - s.cycles > chunkMax[k]) {
				chunkMax[k] = t.cycles - s.cycles;
			}
			if (!t.fail && t.cycles <= cpu->nextEvent) {
				// Every chunk ends on a taken branch.
				s = t;
				pc = t.pc;
				s.taken = true;
				s.jump = pc;
				++chunks;
				continue;
			}
			while (t.undo) {
				--t.undo;
				STORE_32(t.undoVal[t.undo], 0, _nRam(&t, t.undoAddr[t.undo]));
			}
		}
		if (s.cycles >= cpu->nextEvent) {
			break;
		}
		s.pc = pc;
		if (!_nerStep(&s)) {
			break;
		}
		pc = s.pc;
		++steps;
	}
	if (!chunks && !steps) {
		return false;
	}
	memcpy(cpu->gprs, s.r, 15 * sizeof(s.r[0]));
	cpu->cpsr.n = s.n;
	cpu->cpsr.z = s.z;
	cpu->cpsr.c = s.c;
	cpu->cpsr.v = s.v;
	cpu->cycles = s.cycles;
	if (s.taken) {
		// After a taken branch: refill there as it would.
		cpu->gprs[ARM_PC] = pc;
		ThumbWritePC(cpu);
	} else {
		// Mid-sequence: the pipeline as the interpreter's own steps leave it,
		// the prefetch buffer where the last load left it.
		gba->memory.lastPrefetchedPc = s.last;
		if (s.jump) {
			gba->lastJump = s.jump;
		}
		LOAD_16(cpu->prefetch[0], pc & cpu->memory.activeMask, cpu->memory.activeRegion);
		LOAD_16(cpu->prefetch[1], (pc + WORD_SIZE_THUMB) & cpu->memory.activeMask, cpu->memory.activeRegion);
		cpu->gprs[ARM_PC] = pc + WORD_SIZE_THUMB;
	}
	gsNereidaChunks += chunks;
	gsNereidaSteps += steps;
	return true;
}

/* The battle command icon (0x08020CF4, run each time the menu cursor moves
 * to another command): the 32x32 8bpp picture, once decompressed, is
 * remapped byte by byte through the table at r7 into the buffer at r5:
 *   0x08020D36: ldrb r4, [r6, #0]; ldrb r2, [r7, r4]; adds r3, r2, #0;
 *               adds r6, #1; cmp r3, #255; bne 0x08020D72
 *               (0xFF, a colour not seen yet: it takes the next free slot
 *               and its palette entry is copied -- left to the interpreter)
 *   0x08020D72: strb r2, [r5, #0]; movs r3, #1; movs r2, #128; add ip, r3;
 *               lsls r2, r2, #3; adds r5, #1; cmp ip, r2; blt 0x08020D36
 * 1024 passes, ~16K interpreted instructions: two slow frames per move.
 * A mapped byte's pass runs here with the Nereida chunks' costs (RAM through
 * the prefetch stall, taken branches clear lastPrefetchedPc), on a copy kept
 * only when it ends by the next event.
 */
#define GS_ICON_LOOP GS_ROM(0x08020D36u)
#define GS_ICON_MAPPED GS_ROM(0x08020D72u)
#define GS_ICON_EXIT GS_ROM(0x08020D82u)
#define GS_ICON_SUM 0x49FA7DB2u

unsigned gsIconPasses = 0;

static bool _iconCodeOk(struct GBA* gba) {
	static const void* checkedRom;
	static bool ok;
	if (checkedRom == gsRomKey) {
		return ok;
	}
	checkedRom = gsRomKey;
	ok = false;
	uint32_t base = GS_ROM(0x08020D36u) - 0x08000000u;
	if (gba->memory.romSize < base + 0x4C) {
		return false;
	}
	const uint8_t* rom = (const uint8_t*) gba->memory.rom;
	uint32_t h = 0;
	uint32_t i;
	for (i = base; i < base + 0x4C; ++i) {
		h = h * 31 + rom[i];
	}
	ok = h == GS_ICON_SUM;
	return ok;
}

static uint32_t _nLoad8(struct GsNer* s, uint32_t address, uint32_t insn) {
	if (((address >> BASE_OFFSET) - GBA_REGION_EWRAM) > 1) {
		s->fail = true;
		return 0;
	}
	_nRamWait(s, address, insn, 2, false);
	return *_nRam(s, address);
}

static void _nStore8(struct GsNer* s, uint32_t address, uint32_t value, uint32_t insn) {
	if (((address >> BASE_OFFSET) - GBA_REGION_EWRAM) > 1 || s->undo == 8) {
		s->fail = true;
		return;
	}
	_nRamWait(s, address, insn, 1, false);
	s->undoAddr[s->undo] = address & ~3;
	LOAD_32(s->undoVal[s->undo], 0, _nRam(s, address & ~3));
	++s->undo;
	*_nRam(s, address) = value;
}

// One mapped byte, from 0x08020D36 back to it (or on to the exit after the
// last byte); false for a new colour or a non-RAM access.
static bool _iconPass(struct GsNer* s) {
	uint32_t* r = s->r;
	r[4] = _nLoad8(s, r[6], GS_ROM(0x08020D36u));
	if (s->fail) {
		return false;
	}
	r[2] = _nLoad8(s, r[7] + r[4], GS_ROM(0x08020D38u));
	if (s->fail) {
		return false;
	}
	r[3] = _nAdd(s, r[2], 0);
	r[6] = _nAdd(s, r[6], 1);
	_nSub(s, r[3], 255);
	if (s->z) {
		return false;
	}
	_nBranch(s, true);
	s->jump = GS_ICON_MAPPED;
	_nStore8(s, r[5], r[2], GS_ICON_MAPPED);
	if (s->fail) {
		return false;
	}
	r[3] = _nNz(s, 1);
	r[2] = _nNz(s, 128);
	r[12] += r[3];
	_nAlu(s);
	r[2] = _nLsl(s, r[2], 3);
	r[5] = _nAdd(s, r[5], 1);
	_nSub(s, r[12], r[2]);
	s->taken = _nBranch(s, s->n != s->v);
	if (s->taken) {
		s->jump = GS_ICON_LOOP;
		s->pc = GS_ICON_LOOP;
	} else {
		s->pc = GS_ICON_EXIT;
	}
	return true;
}

// Called (arm.c) at 0x08020D36.
__attribute__((noinline)) bool gsTryIconJump(struct ARMCore* cpu) {
	GS_NAT_GATE(2);
	struct GBA* gba = (struct GBA*) cpu->master;
	if (!gsHleParticleEnabled || cpu->memory.load8 != GBALoad8 || cpu->memory.store8 != GBAStore8 ||
	    (uint32_t) gba->memory.activeRegion != (GS_ICON_LOOP >> BASE_OFFSET) || !gsPlainBranches(cpu) ||
	    !_iconCodeOk(gba)) {
		return false;
	}
	struct GsNer s;
	s.cpu = cpu;
	s.mem = &gba->memory;
	memcpy(s.r, cpu->gprs, sizeof(s.r));
	s.n = cpu->cpsr.n;
	s.z = cpu->cpsr.z;
	s.c = cpu->cpsr.c;
	s.v = cpu->cpsr.v;
	s.cycles = cpu->cycles;
	s.last = gba->memory.lastPrefetchedPc;
	s.p = 1 + cpu->memory.activeSeqCycles16;
	s.branch = 2 + cpu->memory.activeNonseqCycles16 + cpu->memory.activeSeqCycles16;
	s.ns = cpu->memory.activeNonseqCycles16 - cpu->memory.activeSeqCycles16;
	s.taken = false;
	s.jump = 0;
	s.pc = GS_ICON_LOOP;
	unsigned passes = 0;
	while (s.pc == GS_ICON_LOOP && s.cycles < cpu->nextEvent) {
		struct GsNer t = s;
		t.fail = false;
		t.undo = 0;
		if (!_iconPass(&t) || t.cycles > cpu->nextEvent) {
			while (t.undo) {
				--t.undo;
				STORE_32(t.undoVal[t.undo], 0, _nRam(&t, t.undoAddr[t.undo]));
			}
			break;
		}
		s = t;
		++passes;
	}
	if (!passes) {
		return false;
	}
	memcpy(cpu->gprs, s.r, 15 * sizeof(s.r[0]));
	cpu->cpsr.n = s.n;
	cpu->cpsr.z = s.z;
	cpu->cpsr.c = s.c;
	cpu->cpsr.v = s.v;
	cpu->cycles = s.cycles;
	if (s.taken) {
		// After the taken blt: refill there as it would.
		cpu->gprs[ARM_PC] = s.pc;
		ThumbWritePC(cpu);
	} else {
		// Past the last byte (blt not taken): as gsTryNereidaJump leaves it.
		gba->memory.lastPrefetchedPc = s.last;
		gba->lastJump = s.jump;
		LOAD_16(cpu->prefetch[0], s.pc & cpu->memory.activeMask, cpu->memory.activeRegion);
		LOAD_16(cpu->prefetch[1], (s.pc + WORD_SIZE_THUMB) & cpu->memory.activeMask, cpu->memory.activeRegion);
		cpu->gprs[ARM_PC] = s.pc + WORD_SIZE_THUMB;
	}
	gsIconPasses += passes;
	return true;
}

/* Golden Sun's text renderer (0x0801CF90 on), one 8x8 glyph: 4bpp font rows
 * (r5, a word each) through the colour table (lr = sl) into the 8bpp text
 * buffer at r0, colour 0 transparent:
 *   0x0801CFDA row:     ldmia r5!, {r2}; movs r4, #3
 *   0x0801CFDE pair:    movs r7, #15; adds r3, r2, #0; ands r3, r7; mov r7, lr;
 *                       ldrb r3, [r7, r3]; cmp r3, #0; beq +2; strb r3, [r0]
 *                       lsrs r2, r2, #4; movs r7, #15; adds r3, r2, #0;
 *                       ands r3, r7; mov r7, sl; ldrb r3, [r7, r3]; adds r0, #1;
 *                       cmp r3, #0; beq +2; strb r3, [r0]
 *                       subs r4, #1; adds r0, #1; lsrs r2, r2, #4; cmp r4, #0;
 *                       bge pair
 *   0x0801D00C row end: movs r2, #1; add r9, r2; mov r3, r9; adds r0, #248;
 *                       cmp r3, #7; ble row
 * ~600 interpreted instructions per glyph: a menu page or a dialog line of
 * them makes the same kind of spike as the command icon. Each unit runs
 * here like the icon's passes (font and colour table in RAM or ROM, the
 * buffer in RAM), on a copy kept only when it ends by the next event.
 */
#define GS_GLYPH_ROW GS_ROM(0x0801CFDAu)
#define GS_GLYPH_PAIR GS_ROM(0x0801CFDEu)
#define GS_GLYPH_ROW_END GS_ROM(0x0801D00Cu)
#define GS_GLYPH_EXIT GS_ROM(0x0801D018u)
#define GS_GLYPH_SUM 0xEB7D9693u

unsigned gsGlyphUnits = 0;

static bool _glyphCodeOk(struct GBA* gba) {
	static const void* checkedRom;
	static bool ok;
	if (checkedRom == gsRomKey) {
		return ok;
	}
	checkedRom = gsRomKey;
	ok = false;
	uint32_t base = GS_ROM(0x0801CFDAu) - 0x08000000u;
	if (gba->memory.romSize < base + 0x3E) {
		return false;
	}
	const uint8_t* rom = (const uint8_t*) gba->memory.rom;
	uint32_t h = 0;
	uint32_t i;
	for (i = base; i < base + 0x3E; ++i) {
		h = h * 31 + rom[i];
	}
	ok = h == GS_GLYPH_SUM;
	return ok;
}

static inline uint32_t _nLsr(struct GsNer* s, uint32_t m, int imm) {
	s->c = (m >> (imm - 1)) & 1;
	return _nNz(s, m >> imm);
}

// ldrb from RAM (through the prefetch stall) or in-bounds ROM (GBAFastLoad8's
// LOAD_CART path: region wait + 2).
static uint32_t _nLoad8Any(struct GsNer* s, uint32_t address, uint32_t insn) {
	uint32_t region = address >> BASE_OFFSET;
	if (region - GBA_REGION_EWRAM <= 1) {
		return _nLoad8(s, address, insn);
	}
	if (region < GBA_REGION_ROM0 || region > GBA_REGION_ROM2_EX || (address & (GBA_SIZE_ROM0 - 1)) >= s->mem->romSize) {
		s->fail = true;
		return 0;
	}
	s->cycles += s->p + s->ns + s->mem->waitstatesNonseq16[region] + 2;
	return ((const uint8_t*) s->mem->rom)[address & (GBA_SIZE_ROM0 - 1)];
}

// ldmia rN!, {one register}: GBAFastLoadMultiple on RAM (through the stall),
// GBALoadMultiple's LOAD_CART path on ROM (no stall).
static uint32_t _nLoadOne(struct GsNer* s, uint32_t address, uint32_t insn) {
	uint32_t region = address >> BASE_OFFSET;
	uint32_t value;
	if (address & 3) {
		s->fail = true;
		return 0;
	}
	if (region - GBA_REGION_EWRAM <= 1) {
		int32_t wait = s->mem->waitstatesSeq32[region] - s->mem->waitstatesNonseq32[region] + 1;
		wait += region == GBA_REGION_IWRAM ? 1 : s->mem->waitstatesSeq32[GBA_REGION_EWRAM] + 1;
		s->cycles += s->p + s->ns + _stall(s->cpu, s->mem, insn + 4, wait, &s->last);
		LOAD_32(value, 0, _nRam(s, address));
		return value;
	}
	if (region < GBA_REGION_ROM0 || region > GBA_REGION_ROM2_EX || (address & (GBA_SIZE_ROM0 - 4)) >= s->mem->romSize) {
		s->fail = true;
		return 0;
	}
	int32_t seq = s->mem->waitstatesSeq32[region];
	s->cycles += s->p + s->ns + 2 * seq - s->mem->waitstatesNonseq32[region] + 2;
	LOAD_32(value, address & (GBA_SIZE_ROM0 - 4), s->mem->rom);
	return value;
}

// One pixel of a pair: colour from the table at `table`, stored unless 0.
static bool _glyphPixel(struct GsNer* s, uint32_t table, uint32_t ldrb, uint32_t strb, bool second) {
	uint32_t* r = s->r;
	r[7] = _nNz(s, 15);
	r[3] = _nAdd(s, r[2], 0);
	r[3] = _nNz(s, r[3] & r[7]);
	r[7] = table;
	_nAlu(s);
	r[3] = _nLoad8Any(s, r[7] + r[3], ldrb);
	if (s->fail) {
		return false;
	}
	if (second) {
		r[0] = _nAdd(s, r[0], 1);
	}
	_nSub(s, r[3], 0);
	if (_nBranch(s, s->z)) {
		s->jump = strb + 2;
		return true;
	}
	_nStore8(s, r[0], r[3], strb);
	return !s->fail;
}

static bool _glyphUnit(struct GsNer* s) {
	uint32_t* r = s->r;
	s->taken = false;
	// The cases in Spain's addresses (gs_rom.h).
	switch (s->pc - GS_ROM(0x0801CFDAu) + 0x0801CFDAu) {
	case 0x0801CFDAu: // GS_GLYPH_ROW
		r[2] = _nLoadOne(s, r[5], GS_GLYPH_ROW);
		if (s->fail) {
			return false;
		}
		r[5] += 4;
		r[4] = _nNz(s, 3);
		s->pc = GS_GLYPH_PAIR;
		return true;
	case 0x0801CFDEu: // GS_GLYPH_PAIR
		if (!_glyphPixel(s, r[ARM_LR], GS_ROM(0x0801CFE6u), GS_ROM(0x0801CFECu), false)) {
			return false;
		}
		r[2] = _nLsr(s, r[2], 4);
		if (!_glyphPixel(s, r[10], GS_ROM(0x0801CFF8u), GS_ROM(0x0801D000u), true)) {
			return false;
		}
		r[4] = _nSub(s, r[4], 1);
		r[0] = _nAdd(s, r[0], 1);
		r[2] = _nLsr(s, r[2], 4);
		_nSub(s, r[4], 0);
		s->taken = _nBranch(s, s->n == s->v);
		s->pc = s->taken ? GS_GLYPH_PAIR : GS_GLYPH_ROW_END;
		break;
	case 0x0801D00Cu: // GS_GLYPH_ROW_END
		r[2] = _nNz(s, 1);
		r[9] += r[2];
		_nAlu(s);
		r[3] = r[9];
		_nAlu(s);
		r[0] = _nAdd(s, r[0], 248);
		_nSub(s, r[3], 7);
		s->taken = _nBranch(s, s->z || s->n != s->v);
		s->pc = s->taken ? GS_GLYPH_ROW : GS_GLYPH_EXIT;
		break;
	default:
		return false;
	}
	if (s->taken) {
		s->jump = s->pc;
	}
	return true;
}

static inline bool _glyphUnitPc(uint32_t pc) {
	return pc == GS_GLYPH_ROW || pc == GS_GLYPH_PAIR || pc == GS_GLYPH_ROW_END;
}

// `size` bytes from `address` within RAM or the ROM (_nLoad8Any, _nLoadOne).
static inline bool _glyphReadable(const struct GBA* gba, uint32_t address, uint32_t size) {
	uint32_t region = address >> BASE_OFFSET;
	if (region != (address + size - 1) >> BASE_OFFSET) {
		return false;
	}
	return region - GBA_REGION_EWRAM <= 1 ||
	    (region >= GBA_REGION_ROM0 && region <= GBA_REGION_ROM2 && (address & (GBA_SIZE_ROM0 - 1)) + size <= gba->memory.romSize);
}

// Called (arm.c) at the glyph loop's PCs.
__attribute__((noinline)) bool gsTryGlyphJump(struct ARMCore* cpu) {
	GS_NAT_GATE(3);
	struct GBA* gba = (struct GBA*) cpu->master;
	uint32_t pc = cpu->gprs[ARM_PC] - WORD_SIZE_THUMB;
	if (!_glyphUnitPc(pc) || !gsHleParticleEnabled || cpu->memory.load8 != GBALoad8 ||
	    cpu->memory.store8 != GBAStore8 || cpu->memory.loadMultiple != GBALoadMultiple ||
	    (uint32_t) gba->memory.activeRegion != (pc >> BASE_OFFSET) || !gsPlainBranches(cpu) || !_glyphCodeOk(gba)) {
		return false;
	}
	struct GsNer s;
	s.cpu = cpu;
	s.mem = &gba->memory;
	memcpy(s.r, cpu->gprs, sizeof(s.r));
	s.n = cpu->cpsr.n;
	s.z = cpu->cpsr.z;
	s.c = cpu->cpsr.c;
	s.v = cpu->cpsr.v;
	s.cycles = cpu->cycles;
	s.last = gba->memory.lastPrefetchedPc;
	s.p = 1 + cpu->memory.activeSeqCycles16;
	s.branch = 2 + cpu->memory.activeNonseqCycles16 + cpu->memory.activeSeqCycles16;
	s.ns = cpu->memory.activeNonseqCycles16 - cpu->memory.activeSeqCycles16;
	s.taken = false;
	s.jump = 0;
	s.pc = pc;
	unsigned units = 0;
	// Nothing to undo while a unit can't reach the event (at most 24
	// instructions, 4 of them on memory, 3 taken branches) nor fail: up to 8
	// rows, the font word aligned, all in RAM or ROM.
	const int32_t most = 32 * s.p + 4 * (s.ns > 0 ? s.ns : 0) + 4 * s.branch + 160;
	const bool plain = s.r[9] <= 7 && !(s.r[5] & 3) && _glyphReadable(gba, s.r[5], 32) && _glyphReadable(gba, s.r[10], 16) &&
	    _glyphReadable(gba, s.r[ARM_LR], 16) && (s.r[0] >> BASE_OFFSET) - GBA_REGION_EWRAM <= 1 &&
	    (s.r[0] >> BASE_OFFSET) == ((s.r[0] + 8 * 264) >> BASE_OFFSET);
	s.fail = false;
	while (_glyphUnitPc(s.pc) && s.cycles < cpu->nextEvent) {
		if (plain && cpu->nextEvent - s.cycles > most) {
			s.undo = 0;
			_glyphUnit(&s);
			++units;
			continue;
		}
		struct GsNer t = s;
		t.fail = false;
		t.undo = 0;
		if (!_glyphUnit(&t) || t.cycles > cpu->nextEvent) {
			while (t.undo) {
				--t.undo;
				STORE_32(t.undoVal[t.undo], 0, _nRam(&t, t.undoAddr[t.undo]));
			}
			break;
		}
		s = t;
		++units;
	}
	if (!units) {
		return false;
	}
	memcpy(cpu->gprs, s.r, 15 * sizeof(s.r[0]));
	cpu->cpsr.n = s.n;
	cpu->cpsr.z = s.z;
	cpu->cpsr.c = s.c;
	cpu->cpsr.v = s.v;
	cpu->cycles = s.cycles;
	if (s.taken) {
		cpu->gprs[ARM_PC] = s.pc;
		ThumbWritePC(cpu);
	} else {
		gba->memory.lastPrefetchedPc = s.last;
		if (s.jump) {
			gba->lastJump = s.jump;
		}
		LOAD_16(cpu->prefetch[0], s.pc & cpu->memory.activeMask, cpu->memory.activeRegion);
		LOAD_16(cpu->prefetch[1], (s.pc + WORD_SIZE_THUMB) & cpu->memory.activeMask, cpu->memory.activeRegion);
		cpu->gprs[ARM_PC] = s.pc + WORD_SIZE_THUMB;
	}
	gsGlyphUnits += units;
	return true;
}

/* A battle loop at 0x0800C130 (ROM Thumb) walks 64 slots of 112 bytes from
 * r8 down every frame; most are empty (word 0 is 0):
 *   0x0800C130: mov r2, r8; ldr r3, [r2, #0]; cmp r3, #0; beq 0x0800C1D8
 *   0x0800C1D8: ldr r3, [sp, #8]; movs r2, #112; subs r3, #1; negs r2, r2;
 *               str r3, [sp, #8]; subs r7, #112; add r8, r2; cmp r3, #0;
 *               bge 0x0800C130
 * An empty slot's 13 instructions run here, with the dead particles' costs
 * (two loads and a store through the prefetch stall, two taken branches),
 * while they end by the next event; a used slot or the last pass goes back
 * to the interpreter. The ROM halfwords are checked once.
 */
#define GS_SLOT_HD GS_ROM(0x0800C130u)
#define GS_SLOT_SKIP GS_ROM(0x0800C1D8u)

unsigned gsSlotSkips = 0;
static bool gsSlotKind0Ok; // used slots of kind 0 are skipped too (world map: 47 of 49)

static bool _slotCodeOk(struct GBA* gba) {
	static const void* checkedRom;
	static bool ok;
	if (checkedRom == gsRomKey) {
		return ok;
	}
	checkedRom = gsRomKey;
	ok = _romSig(gba, GS_SLOT_HD, 4, 0xFEDCED86u) && _romSig(gba, GS_SLOT_SKIP, 9, 0x59AD554Cu);
	// Used slots of kind 0 (mov r3, r8; adds r3, #84; ldrb r3, [r3, #0];
	// movs r2, #15; ands r2, r3; cmp r2, #1; beq; cmp r2, #1; ble skip).
	gsSlotKind0Ok = !ok || _romSig(gba, GS_SLOT_HD + 8, 9, 0x5A1A7AA3u);
	return ok;
}

// A plain RAM word for the loop's loads: its value and GBAFastLoad32's wait.
static bool _slotLoad(struct GBAMemory* memory, uint32_t address, uint32_t* value, int32_t* wait) {
	if (((address >> BASE_OFFSET) - GBA_REGION_EWRAM) > 1 || (address & 3)) {
		return false;
	}
	*wait = 2;
	if ((address >> BASE_OFFSET) == GBA_REGION_IWRAM) {
		LOAD_32(*value, address & (GBA_SIZE_IWRAM - 4), memory->iwram);
	} else {
		LOAD_32(*value, address & (GBA_SIZE_EWRAM - 4), memory->wram);
		*wait += memory->waitstatesNonseq32[GBA_REGION_EWRAM];
	}
	return true;
}

__attribute__((noinline)) bool gsTrySlotScanJump(struct ARMCore* cpu) {
	GS_NAT_GATE(4);
	struct GBA* gba = (struct GBA*) cpu->master;
	struct GBAMemory* memory = &gba->memory;
	if (!gsHleParticleEnabled || cpu->memory.load32 != GBALoad32 || cpu->memory.store32 != GBAStore32 ||
	    memory->activeRegion < GBA_REGION_ROM0 || !gsPlainBranches(cpu) || !_slotCodeOk(gba)) {
		return false;
	}
	int32_t p = 1 + cpu->memory.activeSeqCycles16;
	int32_t branch = 2 + cpu->memory.activeNonseqCycles16 + cpu->memory.activeSeqCycles16;
	int32_t ns = cpu->memory.activeNonseqCycles16 - cpu->memory.activeSeqCycles16;
	uint32_t* r = (uint32_t*) cpu->gprs;
	uint32_t r2 = r[2], r3 = r[3], r7 = r[7], r8 = r[8];
	uint32_t last = memory->lastPrefetchedPc;
	int32_t cycles = cpu->cycles;
	unsigned passes = 0;
	uint32_t sp = r[ARM_SP];
	while (true) {
		uint32_t word, count;
		int32_t wait1, wait2, waitKind = 0;
		if (!_slotLoad(memory, r8, &word, &wait1)) {
			break;
		}
		// A used slot of kind 0 ((byte [r8 + 84] & 15) == 0): the beq falls
		// through, the kind test (9 instructions) ends in a taken ble to the
		// same skip.
		bool used = word != 0;
		if (used) {
			uint32_t at = r8 + 84;
			if (!gsSlotKind0Ok || ((at >> BASE_OFFSET) - GBA_REGION_EWRAM) > 1) {
				break;
			}
			uint8_t kind;
			waitKind = 2;
			if ((at >> BASE_OFFSET) == GBA_REGION_IWRAM) {
				kind = ((const uint8_t*) memory->iwram)[at & (GBA_SIZE_IWRAM - 1)];
			} else {
				kind = ((const uint8_t*) memory->wram)[at & (GBA_SIZE_EWRAM - 1)];
				waitKind += memory->waitstatesNonseq16[GBA_REGION_EWRAM];
			}
			if (kind & 15) {
				break;
			}
		}
		if (!_slotLoad(memory, sp + 8, &count, &wait2)) {
			break;
		}
		uint32_t next = count - 1;
		if ((int32_t) next < 0) {
			break; // bge falls through: the loop's last pass
		}
		uint32_t tLast = last;
		int32_t cost = used ? 22 * p + 2 * branch + 4 * ns : 13 * p + 2 * branch + 3 * ns;
		cost += _stall(cpu, memory, GS_SLOT_HD + 6, wait1, &tLast);
		if (used) {
			cost += _stall(cpu, memory, GS_SLOT_HD + 16, waitKind, &tLast); // ldrb r3, [r3, #0]
		}
		tLast = 0; // beq (or ble) taken
		cost += _stall(cpu, memory, GS_SLOT_SKIP + 4, wait2, &tLast);
		int32_t wait3 = 1 + ((sp >> BASE_OFFSET) == GBA_REGION_IWRAM ? 0 : memory->waitstatesNonseq32[GBA_REGION_EWRAM]);
		cost += _stall(cpu, memory, GS_SLOT_SKIP + 12, wait3, &tLast);
		if (cycles + cost > cpu->nextEvent) {
			break;
		}
		// Committed: the str, then the registers as the instructions leave them.
		if ((sp >> BASE_OFFSET) == GBA_REGION_IWRAM) {
			STORE_32(next, (sp + 8) & (GBA_SIZE_IWRAM - 4), memory->iwram);
		} else {
			STORE_32(next, (sp + 8) & (GBA_SIZE_EWRAM - 4), memory->wram);
		}
		r3 = next;
		r2 = (uint32_t) -112;
		r7 -= 112;
		r8 -= 112;
		last = 0; // bge taken
		cycles += cost;
		++passes;
	}
	if (!passes) {
		return false;
	}
	r[2] = r2;
	r[3] = r3;
	r[7] = r7;
	r[8] = r8;
	// cmp r3, #0 with r3 >= 0.
	cpu->cpsr.n = 0;
	cpu->cpsr.z = !r3;
	cpu->cpsr.c = 1;
	cpu->cpsr.v = 0;
	cpu->cycles = cycles;
	cpu->gprs[ARM_PC] = GS_SLOT_HD;
	ThumbWritePC(cpu);
	gba->lastJump = GS_SLOT_HD;
	gsSlotSkips += passes;
	return true;
}

/* More walks over the same slots, upwards (ROM Thumb; A and B all 64,
 * ~3.9K calls each in the recorded battle, ~90% of the slots empty; C the
 * first 14):
 *   A 0x0800BE96: mov r1, sl; ldr r3, [r1, #0]; cmp r3, #0; bne +0;
 *                 b 0x0800C022
 *     0x0800C022: ldr r3, [sp, #16]; movs r4, #112; subs r3, #1;
 *                 str r3, [sp, #16]; add r8, r4; adds r7, #112; add sl, r4;
 *                 cmp r3, #0; blt +0; b 0x0800BE96
 *   B 0x0800C2F0: movs r3, #0; str r3, [sp, #12]; ldr r2, [r6, #0];
 *                 cmp r2, #0; bne +0; b 0x0800C8FE
 *     0x0800C8FE: ldr r1, [sp, #32]; ldr r2, [sp, #4]; ldr r3, [sp, #0];
 *                 subs r1, #1; adds r2, #112; adds r3, #112; str r1, [sp, #32];
 *                 str r2, [sp, #4]; str r3, [sp, #0]; adds r6, #112;
 *                 cmp r1, #0; blt +0; b 0x0800C2F0
 *   C 0x0800CB5E: ldr r3, [r5, #0]; cmp r3, #0; bne +0; b 0x0800CE2A
 *     0x0800CE2A: ldr r3, [sp, #12]; ldr r4, [sp, #0]; subs r3, #1;
 *                 adds r4, #112; str r3, [sp, #12]; str r4, [sp, #0];
 *                 adds r5, #112; cmp r3, #0; blt +0; b 0x0800CB5E
 * Empty slots' passes (15 / 19 / 14 instructions) like gsTrySlotScanJump; a
 * used slot or the last pass goes back to the interpreter at the head.
 */
#define GS_WALKA_HD GS_ROM(0x0800BE96u)
#define GS_WALKA_SKIP GS_ROM(0x0800C022u)
#define GS_WALKB_HD GS_ROM(0x0800C2F0u)
#define GS_WALKB_SKIP GS_ROM(0x0800C8FEu)
#define GS_WALKC_HD GS_ROM(0x0800CB5Eu)
#define GS_WALKC_SKIP GS_ROM(0x0800CE2Au)

unsigned gsSlotWalkSkips = 0;

static bool _slotWalkCodeOk(struct GBA* gba, int k) {
	static const void* checkedRom;
	static int8_t ok[3];
	if (checkedRom != gsRomKey) {
		checkedRom = gsRomKey;
		memset(ok, 0, sizeof(ok));
	}
	if (ok[k]) {
		return ok[k] > 0;
	}
	bool good;
	if (k == 1) {
		good = _romSig(gba, GS_WALKB_HD, 6, 0x64DCE43Eu) && _romSig(gba, GS_WALKB_SKIP, 13, 0xC02D5850u);
	} else if (k == 2) {
		good = _romSig(gba, GS_WALKC_HD, 4, 0xE8FB50A8u) && _romSig(gba, GS_WALKC_SKIP, 10, 0x38E436C6u);
	} else {
		good = _romSig(gba, GS_WALKA_HD, 5, 0xDAA179FFu) && _romSig(gba, GS_WALKA_SKIP, 10, 0x71B58F1Eu);
	}
	ok[k] = good ? 1 : -1;
	return good;
}

static void _slotStore(struct GBAMemory* memory, uint32_t address, uint32_t value) {
	if ((address >> BASE_OFFSET) == GBA_REGION_IWRAM) {
		STORE_32(value, address & (GBA_SIZE_IWRAM - 4), memory->iwram);
	} else {
		STORE_32(value, address & (GBA_SIZE_EWRAM - 4), memory->wram);
	}
}

// GBAFastStore32's wait for a RAM word (before the stall).
static int32_t _slotStoreWait(struct GBAMemory* memory, uint32_t address) {
	return 1 + ((address >> BASE_OFFSET) == GBA_REGION_IWRAM ? 0 : memory->waitstatesNonseq32[GBA_REGION_EWRAM]);
}

// Called (arm.c) with ARM_PC one halfword past one of the heads.
__attribute__((noinline)) bool gsTrySlotWalkJump(struct ARMCore* cpu) {
	GS_NAT_GATE(5);
	uint32_t hd = cpu->gprs[ARM_PC] - WORD_SIZE_THUMB;
	int k = hd == GS_WALKA_HD ? 0 : hd == GS_WALKB_HD ? 1 : hd == GS_WALKC_HD ? 2 : -1;
	struct GBA* gba = (struct GBA*) cpu->master;
	struct GBAMemory* memory = &gba->memory;
	if (k < 0 || !gsHleParticleEnabled || cpu->memory.load32 != GBALoad32 || cpu->memory.store32 != GBAStore32 ||
	    memory->activeRegion < GBA_REGION_ROM0 || !gsPlainBranches(cpu) || !_slotWalkCodeOk(gba, k)) {
		return false;
	}
	int32_t p = 1 + cpu->memory.activeSeqCycles16;
	int32_t branch = 2 + cpu->memory.activeNonseqCycles16 + cpu->memory.activeSeqCycles16;
	int32_t ns = cpu->memory.activeNonseqCycles16 - cpu->memory.activeSeqCycles16;
	uint32_t* r = (uint32_t*) cpu->gprs;
	uint32_t sp = r[ARM_SP];
	uint32_t last = memory->lastPrefetchedPc;
	int32_t cycles = cpu->cycles;
	unsigned passes = 0;
	uint32_t count = 0;
	if (k == 2) {
		uint32_t r4 = 0, r5 = r[5];
		while (true) {
			uint32_t word, c0;
			int32_t wait, wait12, wait0;
			if (!_slotLoad(memory, r5, &word, &wait) || word || !_slotLoad(memory, sp + 12, &count, &wait12) ||
			    !_slotLoad(memory, sp, &c0, &wait0)) {
				break;
			}
			uint32_t next = count - 1;
			if ((int32_t) next < 0) {
				break;
			}
			int32_t store = _slotStoreWait(memory, sp);
			uint32_t t = last;
			int32_t cost = 14 * p + 2 * branch + 5 * ns;
			cost += _stall(cpu, memory, GS_WALKC_HD + 4, wait, &t);
			t = 0; // b taken
			cost += _stall(cpu, memory, GS_WALKC_SKIP + 4, wait12, &t);
			cost += _stall(cpu, memory, GS_WALKC_SKIP + 6, wait0, &t);
			cost += _stall(cpu, memory, GS_WALKC_SKIP + 12, store, &t);
			cost += _stall(cpu, memory, GS_WALKC_SKIP + 14, store, &t);
			if (cycles + cost > cpu->nextEvent) {
				break;
			}
			r4 = c0 + 112;
			_slotStore(memory, sp + 12, next);
			_slotStore(memory, sp, r4);
			count = next;
			r5 += 112;
			last = 0; // b taken
			cycles += cost;
			++passes;
		}
		if (!passes) {
			return false;
		}
		r[3] = count;
		r[4] = r4;
		r[5] = r5;
	} else if (k == 0) {
		uint32_t r1 = r[1], r7 = r[7], r8 = r[8], sl = r[10];
		while (true) {
			uint32_t word;
			int32_t wait1, wait2;
			if (!_slotLoad(memory, sl, &word, &wait1) || word || !_slotLoad(memory, sp + 16, &count, &wait2)) {
				break;
			}
			uint32_t next = count - 1;
			if ((int32_t) next < 0) {
				break; // blt taken: the loop's last pass
			}
			uint32_t t = last;
			int32_t cost = 15 * p + 2 * branch + 3 * ns;
			cost += _stall(cpu, memory, GS_WALKA_HD + 6, wait1, &t);
			t = 0; // b taken
			cost += _stall(cpu, memory, GS_WALKA_SKIP + 4, wait2, &t);
			cost += _stall(cpu, memory, GS_WALKA_SKIP + 10, _slotStoreWait(memory, sp), &t);
			if (cycles + cost > cpu->nextEvent) {
				break;
			}
			_slotStore(memory, sp + 16, next);
			count = next;
			r1 = sl;
			r7 += 112;
			r8 += 112;
			sl += 112;
			last = 0; // b taken
			cycles += cost;
			++passes;
		}
		if (!passes) {
			return false;
		}
		r[1] = r1;
		r[3] = count;
		r[4] = 112;
		r[7] = r7;
		r[8] = r8;
		r[10] = sl;
	} else {
		uint32_t r2 = 0, r3 = 0, r6 = r[6];
		while (true) {
			uint32_t word, c4, c0;
			int32_t wait, wait32, wait4, wait0;
			// (The slot word is read after the str to [sp, #12].)
			if (r6 == sp + 12 || !_slotLoad(memory, r6, &word, &wait) || word ||
			    !_slotLoad(memory, sp + 32, &count, &wait32) || !_slotLoad(memory, sp + 4, &c4, &wait4) ||
			    !_slotLoad(memory, sp, &c0, &wait0)) {
				break;
			}
			uint32_t next = count - 1;
			if ((int32_t) next < 0) {
				break;
			}
			int32_t store = _slotStoreWait(memory, sp);
			uint32_t t = last;
			int32_t cost = 19 * p + 2 * branch + 8 * ns;
			cost += _stall(cpu, memory, GS_WALKB_HD + 6, store, &t);
			cost += _stall(cpu, memory, GS_WALKB_HD + 8, wait, &t);
			t = 0; // b taken
			cost += _stall(cpu, memory, GS_WALKB_SKIP + 4, wait32, &t);
			cost += _stall(cpu, memory, GS_WALKB_SKIP + 6, wait4, &t);
			cost += _stall(cpu, memory, GS_WALKB_SKIP + 8, wait0, &t);
			cost += _stall(cpu, memory, GS_WALKB_SKIP + 16, store, &t);
			cost += _stall(cpu, memory, GS_WALKB_SKIP + 18, store, &t);
			cost += _stall(cpu, memory, GS_WALKB_SKIP + 20, store, &t);
			if (cycles + cost > cpu->nextEvent) {
				break;
			}
			r2 = c4 + 112;
			r3 = c0 + 112;
			_slotStore(memory, sp + 12, 0);
			_slotStore(memory, sp + 32, next);
			_slotStore(memory, sp + 4, r2);
			_slotStore(memory, sp, r3);
			count = next;
			r6 += 112;
			last = 0; // b taken
			cycles += cost;
			++passes;
		}
		if (!passes) {
			return false;
		}
		r[1] = count;
		r[2] = r2;
		r[3] = r3;
		r[6] = r6;
	}
	// cmp counter, #0 with the counter >= 0.
	cpu->cpsr.n = 0;
	cpu->cpsr.z = !count;
	cpu->cpsr.c = 1;
	cpu->cpsr.v = 0;
	cpu->cycles = cycles;
	cpu->gprs[ARM_PC] = hd;
	ThumbWritePC(cpu);
	gba->lastJump = hd;
	gsSlotWalkSkips += passes;
	return true;
}

/* A palette scale at 0x080C5768 (ROM Thumb, battle flashes): each colour
 * from r7 split by the masks r8 / lr / ip, each part times r0 >> 16, into r6
 *   hd: ldrh r4, [r7, #0]; mov r2, r8; adds r3, r4, #0; ands r3, r2;
 *       mov r1, lr; adds r2, r4, #0; ands r2, r1; muls r3, r0; mov r1, ip;
 *       muls r2, r0; ands r1, r4; muls r1, r0; lsrs r4, r3, #16; mov r3, r8;
 *       ands r4, r3; lsrs r2, r2, #16; mov r3, lr; ands r2, r3; orrs r4, r2;
 *       lsrs r1, r1, #16; mov r2, ip; ands r1, r2; orrs r4, r1; subs r5, #1;
 *       strh r4, [r6, #0]; adds r7, #2; adds r6, #2; cmp r5, #0; bne hd
 * Whole passes while they end by the next event, the last one too: 29
 * instructions at 1 + S16; the ldrh (RAM through the prefetch stall, or
 * ROM: GBAFastLoad16's wait, no stall), the strh (RAM, or palette RAM
 * through GBAStore16) and each muls (ARM_WAIT_SMUL on its rd through
 * the stall) N-S more; the taken bne 2 + N16 + S16.
 */
#define GS_PALSCALE_HD GS_ROM(0x080C5768u)
#define GS_PALSCALE_EXIT GS_ROM(0x080C57A2u)

unsigned gsPalScalePasses = 0;

static inline bool _rowRam(uint32_t address);
static void _thumbLeave(struct ARMCore* cpu, struct GBA* gba, uint32_t pc, bool taken, uint32_t last, uint32_t jump);

static bool _palScaleCodeOk(struct GBA* gba) {
	static const void* checkedRom;
	static bool ok;
	if (checkedRom == gsRomKey) {
		return ok;
	}
	checkedRom = gsRomKey;
	ok = _romSig(gba, GS_PALSCALE_HD, 29, 0x1B2CF3F1u);
	return ok;
}

static int32_t _smulWait(uint32_t r) {
	if ((r & 0xFFFFFF00) == 0xFFFFFF00 || !(r & 0xFFFFFF00)) {
		return 1;
	} else if ((r & 0xFFFF0000) == 0xFFFF0000 || !(r & 0xFFFF0000)) {
		return 2;
	} else if ((r & 0xFF000000) == 0xFF000000 || !(r & 0xFF000000)) {
		return 3;
	}
	return 4;
}

// Called (arm.c) with ARM_PC one halfword past the head.
__attribute__((noinline)) bool gsTryPalScaleJump(struct ARMCore* cpu) {
	GS_NAT_GATE(6);
	struct GBA* gba = (struct GBA*) cpu->master;
	struct GBAMemory* memory = &gba->memory;
	if (!gsHleParticleEnabled || cpu->memory.load16 != GBALoad16 || cpu->memory.store16 != GBAStore16 ||
	    memory->activeRegion < GBA_REGION_ROM0 || !gsPlainBranches(cpu) || !_palScaleCodeOk(gba)) {
		return false;
	}
	int32_t p = 1 + cpu->memory.activeSeqCycles16;
	int32_t branch = 2 + cpu->memory.activeNonseqCycles16 + cpu->memory.activeSeqCycles16;
	int32_t ns = cpu->memory.activeNonseqCycles16 - cpu->memory.activeSeqCycles16;
	uint32_t* r = (uint32_t*) cpu->gprs;
	uint32_t r0 = r[0], r1 = r[1], r2 = r[2], r3 = r[3], r4 = r[4], r5 = r[5], r6 = r[6], r7 = r[7];
	uint32_t m8 = r[8], mlr = r[14], mip = r[12];
	uint32_t last = memory->lastPrefetchedPc;
	int32_t cycles = cpu->cycles;
	unsigned passes = 0;
	bool more = true;
	while (more) {
		uint32_t from = r7 & ~1u, to = r6 & ~1u;
		uint32_t c;
		bool romIn = false;
		int32_t loadWait = 2;
		if (_rowRam(from)) {
			if ((from >> BASE_OFFSET) == GBA_REGION_IWRAM) {
				LOAD_16(c, from & (GBA_SIZE_IWRAM - 2), memory->iwram);
			} else {
				LOAD_16(c, from & (GBA_SIZE_EWRAM - 2), memory->wram);
				loadWait += memory->waitstatesNonseq16[GBA_REGION_EWRAM];
			}
		} else if ((from >> BASE_OFFSET) >= GBA_REGION_ROM0 && (from >> BASE_OFFSET) <= GBA_REGION_ROM2 &&
		           (from & (GBA_SIZE_ROM0 - 2)) < memory->romSize) {
			LOAD_16(c, from & (GBA_SIZE_ROM0 - 2), memory->rom);
			loadWait += memory->waitstatesNonseq16[from >> BASE_OFFSET];
			romIn = true;
		} else {
			break;
		}
		bool palOut = (to >> BASE_OFFSET) == GBA_REGION_PALETTE_RAM;
		if (!palOut && !_rowRam(to)) {
			break;
		}
		if (r7 & 1) {
			c = ROR(c, 8); // GBAFastLoad16 / GBALoad16's misaligned rotate
		}
		uint32_t a3 = c & m8, a2 = c & mlr, a1 = mip & c;
		uint32_t n5 = r5 - 1;
		uint32_t value = (((a3 * r0) >> 16) & m8) | (((a2 * r0) >> 16) & mlr) | (((a1 * r0) >> 16) & mip);
		uint32_t t = last;
		int32_t cost = 29 * p + 5 * ns;
		if (romIn) {
			cost += loadWait;
		} else {
			cost += _stall(cpu, memory, GS_PALSCALE_HD + 4, loadWait, &t);
		}
		cost += _stall(cpu, memory, GS_PALSCALE_HD + 0x12, _smulWait(a3), &t);
		cost += _stall(cpu, memory, GS_PALSCALE_HD + 0x16, _smulWait(a2), &t);
		cost += _stall(cpu, memory, GS_PALSCALE_HD + 0x1A, _smulWait(a1), &t);
		int32_t storeWait = 1;
		if (!palOut && (to >> BASE_OFFSET) == GBA_REGION_EWRAM) {
			storeWait += memory->waitstatesNonseq16[GBA_REGION_EWRAM];
		}
		cost += _stall(cpu, memory, GS_PALSCALE_HD + 0x34, storeWait, &t);
		more = n5 != 0;
		if (more) {
			cost += branch;
			t = 0;
		}
		if (cycles + cost > cpu->nextEvent) {
			more = true;
			break;
		}
		if (palOut) {
			uint32_t a = to & (GBA_SIZE_PALETTE_RAM - 2);
			uint16_t old;
			LOAD_16(old, a, gba->video.palette);
			if (old != (uint16_t) value) {
				STORE_16(value, a, gba->video.palette);
				gba->video.renderer->writePalette(gba->video.renderer, a, value);
			}
		} else if ((to >> BASE_OFFSET) == GBA_REGION_IWRAM) {
			STORE_16(value, to & (GBA_SIZE_IWRAM - 2), memory->iwram);
		} else {
			STORE_16(value, to & (GBA_SIZE_EWRAM - 2), memory->wram);
		}
		r1 = ((a1 * r0) >> 16) & mip;
		r2 = mip;
		r3 = mlr;
		r4 = value;
		r5 = n5;
		r6 += 2;
		r7 += 2;
		last = t;
		cycles += cost;
		++passes;
	}
	if (!passes) {
		return false;
	}
	r[1] = r1;
	r[2] = r2;
	r[3] = r3;
	r[4] = r4;
	r[5] = r5;
	r[6] = r6;
	r[7] = r7;
	// cmp r5, #0
	cpu->cpsr.n = r5 >> 31;
	cpu->cpsr.z = !r5;
	cpu->cpsr.c = 1;
	cpu->cpsr.v = 0;
	cpu->cycles = cycles;
	_thumbLeave(cpu, gba, more ? GS_PALSCALE_HD : GS_PALSCALE_EXIT, more, last, passes > 1 ? GS_PALSCALE_HD : 0);
	gsPalScalePasses += passes;
	return true;
}

/* The inner loop of a pixel-row merge at 0x0802098C (ROM Thumb, ~25K calls
 * in the replay, 8 rows of 8 nibbles each): picks each nibble of r4 or r1
 * by whether r4 > r5 and shifts it into r2:
 *   0x080209CE: lsls r2, r2, #4; cmp r4, r5; bls 0x080209D8
 *               lsrs r3, r4, #28; b 0x080209DA
 *   0x080209D8: lsrs r3, r1, #28
 *   0x080209DA: adds r2, r2, r3; subs r0, #1; lsls r4, r4, #4;
 *               lsls r1, r1, #4; cmp r0, #0; bge 0x080209CE
 * Registers and branches only: each instruction costs 1 + S16, a taken
 * branch 2 + N16 + S16 more (and resets lastPrefetchedPc). Whole passes
 * from the loop head while they end by the next event, like the slot scan.
 */
#define GS_NIB_HD GS_ROM(0x080209CEu)
#define GS_NIB_EXIT GS_ROM(0x080209E6u)

unsigned gsNibblePasses = 0;

static bool _nibCodeOk(struct GBA* gba) {
	static const void* checkedRom;
	static bool ok;
	if (checkedRom == gsRomKey) {
		return ok;
	}
	checkedRom = gsRomKey;
	ok = true;
	ok = ok && _romSig(gba, GS_NIB_HD, 12, 0x240A37DEu);
	return ok;
}

__attribute__((noinline)) bool gsTryNibbleJump(struct ARMCore* cpu) {
	GS_NAT_GATE(7);
	struct GBA* gba = (struct GBA*) cpu->master;
	struct GBAMemory* memory = &gba->memory;
	if (!gsHleParticleEnabled || memory->activeRegion < GBA_REGION_ROM0 || !gsPlainBranches(cpu) || !_nibCodeOk(gba)) {
		return false;
	}
	int32_t p = 1 + cpu->memory.activeSeqCycles16;
	int32_t branch = 2 + cpu->memory.activeNonseqCycles16 + cpu->memory.activeSeqCycles16;
	uint32_t* r = (uint32_t*) cpu->gprs;
	uint32_t r0 = r[0], r1 = r[1], r2 = r[2], r3 = r[3], r4 = r[4], r5 = r[5];
	int32_t cycles = cpu->cycles;
	unsigned passes = 0;
	uint32_t jump = 0;
	bool done = false;
	while (!done) {
		// bls taken (r4 <= r5): one instruction fewer than lsrs + b.
		bool low = r4 <= r5;
		int32_t cost = (low ? 10 : 11) * p + branch;
		bool last = (int32_t) (r0 - 1) < 0;
		if (!last) {
			cost += branch;
		}
		if (cycles + cost > cpu->nextEvent) {
			break;
		}
		done = last;
		r3 = (low ? r1 : r4) >> 28;
		r2 = (r2 << 4) + r3;
		r0 -= 1;
		r4 <<= 4;
		r1 <<= 4;
		jump = low ? GS_ROM(0x080209D8u) : GS_ROM(0x080209DAu);
		cycles += cost;
		++passes;
	}
	if (!passes) {
		return false;
	}
	r[0] = r0;
	r[1] = r1;
	r[2] = r2;
	r[3] = r3;
	r[4] = r4;
	// cmp r0, #0
	cpu->cpsr.n = r0 >> 31;
	cpu->cpsr.z = !r0;
	cpu->cpsr.c = 1;
	cpu->cpsr.v = 0;
	cpu->cycles = cycles;
	if (!done) {
		cpu->gprs[ARM_PC] = GS_NIB_HD;
		ThumbWritePC(cpu);
	} else {
		// bge falls through after the bls / b taken in the last pass.
		memory->lastPrefetchedPc = 0;
		gba->lastJump = jump;
		LOAD_16(cpu->prefetch[0], GS_NIB_EXIT & cpu->memory.activeMask, cpu->memory.activeRegion);
		LOAD_16(cpu->prefetch[1], (GS_NIB_EXIT + WORD_SIZE_THUMB) & cpu->memory.activeMask, cpu->memory.activeRegion);
		cpu->gprs[ARM_PC] = GS_NIB_EXIT + WORD_SIZE_THUMB;
	}
	gsNibblePasses += passes;
	return true;
}

// Leaves a ROM Thumb loop native at `pc`: after a taken branch as the
// branch would (ThumbWritePC: lastJump, lastPrefetchedPc 0); after a
// fall-through with the prefetch-stall state the last access left (`last`)
// and lastJump at the last taken branch's target (0: none in the native).
static void _thumbLeave(struct ARMCore* cpu, struct GBA* gba, uint32_t pc, bool taken, uint32_t last, uint32_t jump) {
	if (taken) {
		cpu->gprs[ARM_PC] = pc;
		ThumbWritePC(cpu);
		return;
	}
	gba->memory.lastPrefetchedPc = last;
	if (jump) {
		gba->lastJump = jump;
	}
	LOAD_16(cpu->prefetch[0], pc & cpu->memory.activeMask, cpu->memory.activeRegion);
	LOAD_16(cpu->prefetch[1], (pc + WORD_SIZE_THUMB) & cpu->memory.activeMask, cpu->memory.activeRegion);
	cpu->gprs[ARM_PC] = pc + WORD_SIZE_THUMB;
}

/* Four halfword fills in the scanline-table builder at 0x080C4B58 (ROM
 * Thumb, ~2.4M passes in the replay), all
 *   hd: adds r5, #1; strh rS, [r7, #0]; adds r7, #2; cmp r5, X; bls/bcc hd
 * with X an immediate or r6. Whole passes from the head while they end by
 * the next event, like the slot scan: 5 instructions at 1 + S16, the strh's
 * N-S and wait through the prefetch stall, the taken branch 2 + N16 + S16.
 * The loop shape is checked in ROM once per head.
 */
static const uint32_t gsFillHeads[] = { 0x080C4B58u, 0x080C4B76u, 0x080C4BBAu, 0x080C4BCAu };

struct GsFillLoop {
	int8_t ok; // 0 unchecked, 1 usable, -1 not this code
	uint8_t rs; // strh source
	bool imm; // cmp r5, #imm (else cmp r5, r6)
	bool ls; // bls (else bcc)
	uint8_t value; // the immediate
};
static struct GsFillLoop gsFillLoops[4];
static const void* gsFillRom;

unsigned gsFillPasses = 0;

static bool _fillDecode(struct GBA* gba, uint32_t hd, struct GsFillLoop* l) {
	uint16_t op[5];
	int i;
	for (i = 0; i < 5; ++i) {
		if (!_romHalf(gba, hd + i * 2, &op[i])) {
			return false;
		}
	}
	if (op[0] != 0x3501 || (op[1] & 0xFFF8) != 0x8038 || op[2] != 0x3702) {
		return false;
	}
	l->rs = op[1] & 7;
	if ((op[3] & 0xFF00) == 0x2D00) {
		l->imm = true;
		l->value = op[3] & 0xFF;
	} else if (op[3] == 0x42B5) {
		l->imm = false;
	} else {
		return false;
	}
	if (op[4] == 0xD9FA) {
		l->ls = true;
	} else if (op[4] == 0xD3FA) {
		l->ls = false;
	} else {
		return false;
	}
	return l->rs != 5 && l->rs != 7;
}

// Called (arm.c) with ARM_PC one halfword past one of the heads.
__attribute__((noinline)) bool gsTryFillJump(struct ARMCore* cpu) {
	GS_NAT_GATE(8);
	struct GBA* gba = (struct GBA*) cpu->master;
	struct GBAMemory* memory = &gba->memory;
	uint32_t hd = cpu->gprs[ARM_PC] - WORD_SIZE_THUMB;
	int k;
	for (k = 0; k < 4 && GS_ROM(gsFillHeads[k]) != hd; ++k) {
	}
	if (k == 4 || !gsHleParticleEnabled || cpu->memory.store16 != GBAStore16 || memory->activeRegion < GBA_REGION_ROM0 ||
	    !gsPlainBranches(cpu)) {
		return false;
	}
	if (gsFillRom != gsRomKey) {
		gsFillRom = gsRomKey;
		memset(gsFillLoops, 0, sizeof(gsFillLoops));
	}
	struct GsFillLoop* l = &gsFillLoops[k];
	if (!l->ok) {
		l->ok = _fillDecode(gba, hd, l) ? 1 : -1;
	}
	if (l->ok < 0) {
		return false;
	}
	int32_t p = 1 + cpu->memory.activeSeqCycles16;
	int32_t branch = 2 + cpu->memory.activeNonseqCycles16 + cpu->memory.activeSeqCycles16;
	int32_t ns = cpu->memory.activeNonseqCycles16 - cpu->memory.activeSeqCycles16;
	uint32_t* r = (uint32_t*) cpu->gprs;
	uint32_t r5 = r[5], r7 = r[7];
	uint16_t value = r[l->rs];
	uint32_t limit = l->imm ? l->value : r[6];
	uint32_t last = memory->lastPrefetchedPc;
	int32_t cycles = cpu->cycles;
	unsigned passes = 0;
	bool taken = true;
	uint32_t d = 0;
	while (taken) {
		uint32_t region = r7 >> BASE_OFFSET;
		if (region - GBA_REGION_EWRAM > 1) {
			break;
		}
		int32_t wait = 1 + (region == GBA_REGION_IWRAM ? 0 : memory->waitstatesNonseq16[GBA_REGION_EWRAM]);
		uint32_t tLast = last;
		int32_t cost = 5 * p + ns + _stall(cpu, memory, hd + 6, wait, &tLast);
		uint32_t n5 = r5 + 1;
		uint32_t nd = n5 - limit;
		bool c = n5 >= limit;
		bool next = l->ls ? (!c || !nd) : !c;
		if (next) {
			cost += branch;
		}
		if (cycles + cost > cpu->nextEvent) {
			break;
		}
		if (region == GBA_REGION_IWRAM) {
			STORE_16(value, r7 & (GBA_SIZE_IWRAM - 2), memory->iwram);
		} else {
			STORE_16(value, r7 & (GBA_SIZE_EWRAM - 2), memory->wram);
		}
		r5 = n5;
		r7 += 2;
		d = nd;
		last = next ? 0 : tLast;
		taken = next;
		cycles += cost;
		++passes;
	}
	if (!passes) {
		return false;
	}
	r[5] = r5;
	r[7] = r7;
	// cmp r5, X
	cpu->cpsr.n = d >> 31;
	cpu->cpsr.z = !d;
	cpu->cpsr.c = r5 >= limit;
	cpu->cpsr.v = ((r5 ^ limit) & (r5 ^ d)) >> 31;
	cpu->cycles = cycles;
	// A fall-through pass after taken ones: lastJump is the head.
	_thumbLeave(cpu, gba, taken ? hd : hd + 10, taken, last, passes > 1 ? hd : 0);
	gsFillPasses += passes;
	return true;
}

/* A lookup at 0x08004494 (ROM Thumb, ~1.3M passes in the replay) through
 * 8-byte entries for one whose byte 5 is r7, r5 counting down:
 *   hd: subs r5, #1; cmp r5, #0; beq 0x080044AA; adds r6, #8;
 *       ldrb r3, [r6, #5]; cmp r3, r7; bne hd
 * Whole passes from the head while they end by the next event: one that
 * doesn't match (bne taken, the ldrb through the prefetch stall) or the
 * end of the list (beq taken). A match is left to the interpreter.
 */
#define GS_FIND_HD GS_ROM(0x08004494u)
#define GS_FIND_END GS_ROM(0x080044AAu)

unsigned gsFindPasses = 0;

static bool _findCodeOk(struct GBA* gba) {
	static const void* checkedRom;
	static bool ok;
	if (checkedRom == gsRomKey) {
		return ok;
	}
	checkedRom = gsRomKey;
	ok = true;
	ok = ok && _romSig(gba, GS_FIND_HD, 7, 0x527DABA3u);
	return ok;
}

// Called (arm.c) with ARM_PC one halfword past the head.
__attribute__((noinline)) bool gsTryFindJump(struct ARMCore* cpu) {
	GS_NAT_GATE(9);
	struct GBA* gba = (struct GBA*) cpu->master;
	struct GBAMemory* memory = &gba->memory;
	if (!gsHleParticleEnabled || cpu->memory.load8 != GBALoad8 || memory->activeRegion < GBA_REGION_ROM0 ||
	    !gsPlainBranches(cpu) || !_findCodeOk(gba)) {
		return false;
	}
	int32_t p = 1 + cpu->memory.activeSeqCycles16;
	int32_t branch = 2 + cpu->memory.activeNonseqCycles16 + cpu->memory.activeSeqCycles16;
	int32_t ns = cpu->memory.activeNonseqCycles16 - cpu->memory.activeSeqCycles16;
	uint32_t* r = (uint32_t*) cpu->gprs;
	uint32_t r3 = r[3], r5 = r[5], r6 = r[6], r7 = r[7];
	uint32_t last = memory->lastPrefetchedPc;
	int32_t cycles = cpu->cycles;
	unsigned passes = 0;
	bool end = false;
	while (true) {
		uint32_t n5 = r5 - 1;
		if (!n5) {
			// subs; cmp; beq taken.
			int32_t cost = 3 * p + branch;
			if (cycles + cost > cpu->nextEvent) {
				break;
			}
			r5 = n5;
			cycles += cost;
			end = true;
			++passes;
			break;
		}
		uint32_t address = r6 + 8 + 5;
		uint32_t region = address >> BASE_OFFSET;
		if (region - GBA_REGION_EWRAM > 1) {
			break;
		}
		uint8_t byte = region == GBA_REGION_IWRAM ? ((uint8_t*) memory->iwram)[address & (GBA_SIZE_IWRAM - 1)]
		                                          : ((uint8_t*) memory->wram)[address & (GBA_SIZE_EWRAM - 1)];
		if (byte == r7) {
			break; // a match: the interpreter's
		}
		int32_t wait = 2 + (region == GBA_REGION_IWRAM ? 0 : memory->waitstatesNonseq16[GBA_REGION_EWRAM]);
		uint32_t tLast = last;
		int32_t cost = 7 * p + ns + branch + _stall(cpu, memory, GS_FIND_HD + 8 + 4, wait, &tLast);
		if (cycles + cost > cpu->nextEvent) {
			break;
		}
		r5 = n5;
		r6 += 8;
		r3 = byte;
		last = 0; // bne taken
		cycles += cost;
		++passes;
	}
	if (!passes) {
		return false;
	}
	r[3] = r3;
	r[5] = r5;
	r[6] = r6;
	if (end) {
		// cmp r5, #0 with r5 == 0.
		cpu->cpsr.n = 0;
		cpu->cpsr.z = 1;
		cpu->cpsr.c = 1;
		cpu->cpsr.v = 0;
	} else {
		// cmp r3, r7 with r3 != r7.
		uint32_t d = r3 - r7;
		cpu->cpsr.n = d >> 31;
		cpu->cpsr.z = 0;
		cpu->cpsr.c = r3 >= r7;
		cpu->cpsr.v = ((r3 ^ r7) & (r3 ^ d)) >> 31;
	}
	cpu->cycles = cycles;
	_thumbLeave(cpu, gba, end ? GS_FIND_END : GS_FIND_HD, true, last, 0);
	gsFindPasses += passes;
	return true;
}

/* The pixel-row merge's outer loop (one pass per row, 8 rows a call):
 *   0x080209AA: ldr r0, [sp]; ldmia r0!, {r4}; adds r3, r0, #0; str r3, [sp];
 *               ldr r0, [sp, #4]; ldmia r0!, {r1}; adds r3, r0, #0; movs r2, #0;
 *               str r3, [sp, #4]; cmp r6, #0; bge 0x080209C6
 *               mov r3, r8; lsrs r4, r3; b 0x080209CA
 *   0x080209C6: mov r0, lr; lsls r4, r0
 *   0x080209CA: ldr r5, [pc, #52]; movs r0, #7; (the nibble loop above)
 *   0x080209E6: stmia r7!, {r2}; movs r2, #1; add ip, r2; mov r3, ip;
 *               cmp r3, #7; ble 0x080209AA
 * Whole rows from the head while they end by the next event: the RAM
 * accesses through the prefetch stall in order (lastPrefetchedPc chained,
 * reset by each taken branch), the ROM literal at its own wait without
 * one, the register shifts one cycle more. Anything not in RAM: the
 * interpreter's.
 */
#define GS_NIBROW_HD GS_ROM(0x080209AAu)
#define GS_NIBROW_EXIT GS_ROM(0x080209F2u)
#define GS_NIBROW_LITERAL GS_ROM(0x08020A00u)

unsigned gsNibbleRows = 0;
unsigned gsNibbleRowStops = 0; // a row source or destination elsewhere
unsigned gsNibbleRowParts = 0; // rows run only up to the nibble loop
unsigned gsNibbleTails = 0;
uint32_t gsNibbleRowStopAt;

static inline bool _rowRam(uint32_t address);
static inline uint32_t _rowLoad(struct GBAMemory* memory, uint32_t address);
static inline int32_t _rowLdm1Wait(struct GBAMemory* memory, uint32_t address);
static inline bool _rowVram(uint32_t address);

// One-register ldmia from in-bounds cartridge ROM: GBALoadMultiple's LOAD_CART
// path, no prefetch stall (the data address is not below ROM0).
static inline bool _rowRom(struct GBAMemory* memory, uint32_t address) {
	uint32_t region = address >> BASE_OFFSET;
	return region >= GBA_REGION_ROM0 && region <= GBA_REGION_ROM2_EX && (address & (GBA_SIZE_ROM0 - 4)) < memory->romSize;
}

static inline int32_t _rowRomLdm1Wait(struct GBAMemory* memory, uint32_t address) {
	int region = address >> BASE_OFFSET;
	return memory->waitstatesSeq32[region] - memory->waitstatesNonseq32[region] + memory->waitstatesSeq32[region] + 2;
}

static inline uint32_t _rowSrcLoad(struct GBA* gba, uint32_t address) {
	struct GBAMemory* memory = &gba->memory;
	if (_rowRam(address)) {
		return _rowLoad(memory, address);
	}
	uint32_t value;
	if (_rowVram(address)) {
		LOAD_32(value, address & 0x0001FFFC, gba->video.vram);
		return value;
	}
	LOAD_32(value, address & (GBA_SIZE_ROM0 - 4), memory->rom);
	return value;
}

// BG VRAM (the stall range of every mode): one-register ldmia / stmia as
// GBALoadMultiple / GBAStoreMultiple with LOAD_VRAM / STORE_VRAM, the PPU
// stall asked with cpu->cycles where the instruction starts, then the
// prefetch stall like any address below ROM0.
extern int32_t gsMemoryStallVRAM(struct GBA* gba, int32_t wait, int extra);

static inline bool _rowVram(uint32_t address) {
	return (address >> BASE_OFFSET) == GBA_REGION_VRAM && (address & 0x0001FFFF) + 3 < 0x00010000;
}

static int32_t _rowVramWait(struct ARMCore* cpu, struct GBA* gba, int32_t start, bool load) {
	struct GBAMemory* memory = &gba->memory;
	int32_t wait = memory->waitstatesSeq32[GBA_REGION_VRAM] - memory->waitstatesNonseq32[GBA_REGION_VRAM];
	++wait;
	if (gba->video.stallMask) {
		int32_t saved = cpu->cycles;
		cpu->cycles = start;
		wait += gsMemoryStallVRAM(gba, wait, 1);
		cpu->cycles = saved;
	}
	++wait;
	if (load) {
		++wait;
	}
	return wait;
}

static inline bool _rowSrcOk(struct GBAMemory* memory, uint32_t address) {
	return _rowRam(address) || _rowRom(memory, address) || _rowVram(address);
}

// The ldmia's cost from its source (`start`: the cycle it starts at),
// chaining the stall state below ROM0.
static inline int32_t _rowLdm1(struct ARMCore* cpu, struct GBA* gba, uint32_t pc, uint32_t address, int32_t start,
                               uint32_t* last) {
	struct GBAMemory* memory = &gba->memory;
	if (_rowRam(address)) {
		return _stall(cpu, memory, pc, _rowLdm1Wait(memory, address), last);
	}
	if (_rowVram(address)) {
		return _stall(cpu, memory, pc, _rowVramWait(cpu, gba, start, true), last);
	}
	return _rowRomLdm1Wait(memory, address);
}

static bool _nibRowCodeOk(struct GBA* gba) {
	static const void* checkedRom;
	static bool ok;
	if (checkedRom == gsRomKey) {
		return ok;
	}
	checkedRom = gsRomKey;
	// Through a volatile pointer: GCC otherwise folds the table's address
	// minus 0x080209AA into one literal, an absolute relocation with the top
	// bits set that Azahar's 3dsx loader rejects ("Failed to load ROM").
	ok = true;
	ok = ok && _romSig(gba, GS_NIBROW_HD, 36, 0x94BC24AEu);
	return ok;
}

static inline bool _rowRam(uint32_t address) {
	return ((address >> BASE_OFFSET) - GBA_REGION_EWRAM) <= 1;
}

static inline uint32_t _rowLoad(struct GBAMemory* memory, uint32_t address) {
	uint32_t value;
	if ((address >> BASE_OFFSET) == GBA_REGION_IWRAM) {
		LOAD_32(value, address & (GBA_SIZE_IWRAM - 4), memory->iwram);
	} else {
		LOAD_32(value, address & (GBA_SIZE_EWRAM - 4), memory->wram);
	}
	return value;
}

static inline void _rowStore(struct GBAMemory* memory, uint32_t address, uint32_t value) {
	if ((address >> BASE_OFFSET) == GBA_REGION_IWRAM) {
		STORE_32(value, address & (GBA_SIZE_IWRAM - 4), memory->iwram);
	} else {
		STORE_32(value, address & (GBA_SIZE_EWRAM - 4), memory->wram);
	}
}

// GBAFastLoad32 / GBAFastStore32 / one-register ldmia / stmia waits before
// the stall.
static inline int32_t _rowLdrWait(struct GBAMemory* memory, uint32_t address) {
	return 2 + ((address >> BASE_OFFSET) == GBA_REGION_IWRAM ? 0 : memory->waitstatesNonseq32[GBA_REGION_EWRAM]);
}

static inline int32_t _rowStrWait(struct GBAMemory* memory, uint32_t address) {
	return 1 + ((address >> BASE_OFFSET) == GBA_REGION_IWRAM ? 0 : memory->waitstatesNonseq32[GBA_REGION_EWRAM]);
}

static inline int32_t _rowLdm1Wait(struct GBAMemory* memory, uint32_t address) {
	if ((address >> BASE_OFFSET) == GBA_REGION_IWRAM) {
		return memory->waitstatesSeq32[GBA_REGION_IWRAM] - memory->waitstatesNonseq32[GBA_REGION_IWRAM] + 2;
	}
	int32_t seq = memory->waitstatesSeq32[GBA_REGION_EWRAM];
	return seq - memory->waitstatesNonseq32[GBA_REGION_EWRAM] + seq + 2;
}

static inline int32_t _rowStm1Wait(struct GBAMemory* memory, uint32_t address) {
	int region = address >> BASE_OFFSET;
	int32_t wait = memory->waitstatesSeq32[region] - memory->waitstatesNonseq32[region];
	return wait + 1 + (region == GBA_REGION_IWRAM ? 0 : memory->waitstatesSeq32[GBA_REGION_EWRAM]);
}

// Called (arm.c) with ARM_PC one halfword past the head.
__attribute__((noinline)) bool gsTryNibbleRowJump(struct ARMCore* cpu) {
	GS_NAT_GATE(10);
	struct GBA* gba = (struct GBA*) cpu->master;
	struct GBAMemory* memory = &gba->memory;
	if (!gsHleParticleEnabled || cpu->memory.load32 != GBALoad32 || cpu->memory.store32 != GBAStore32 ||
	    cpu->memory.loadMultiple != GBALoadMultiple || cpu->memory.storeMultiple != GBAStoreMultiple ||
	    memory->activeRegion < GBA_REGION_ROM0 || !gsPlainBranches(cpu) || !_nibRowCodeOk(gba) ||
	    (GS_NIBROW_LITERAL & (GBA_SIZE_ROM0 - 1)) + 4 > memory->romSize) {
		return false;
	}
	int32_t p = 1 + cpu->memory.activeSeqCycles16;
	int32_t branch = 2 + cpu->memory.activeNonseqCycles16 + cpu->memory.activeSeqCycles16;
	int32_t ns = cpu->memory.activeNonseqCycles16 - cpu->memory.activeSeqCycles16;
	int32_t romWait = memory->waitstatesNonseq32[GS_NIBROW_LITERAL >> BASE_OFFSET] + 2;
	uint32_t literal;
	LOAD_32(literal, GS_NIBROW_LITERAL & (GBA_SIZE_ROM0 - 4), memory->rom);
	uint32_t* r = (uint32_t*) cpu->gprs;
	uint32_t sp = r[ARM_SP];
	uint32_t last = memory->lastPrefetchedPc;
	int32_t cycles = cpu->cycles;
	unsigned rows = 0;
	bool done = false;
	uint32_t jump = 0;
	bool partial = false, partCarry = false;
	uint32_t partJump = 0;
	uint32_t r0 = r[0], r1 = r[1], r2 = r[2], r3 = r[3], r4 = r[4], r5 = r[5], r7 = r[7], ip = r[12];
	while (!done) {
		if (!_rowRam(sp) || !_rowRam(sp + 7)) {
			break;
		}
		uint32_t src0 = _rowLoad(memory, sp), src1 = _rowLoad(memory, sp + 4);
		bool vramOut = _rowVram(r7);
		if (!_rowSrcOk(memory, src0) || !_rowSrcOk(memory, src1) || !(_rowRam(r7) || vramOut)) {
			++gsNibbleRowStops;
			gsNibbleRowStopAt = !_rowSrcOk(memory, src0) ? src0 : !_rowSrcOk(memory, src1) ? src1 : r7;
			break;
		}
		// Costs in program order.
		uint32_t t = last;
		int32_t cost = 0;
		cost += p + ns + _stall(cpu, memory, GS_ROM(0x080209AEu), _rowLdrWait(memory, sp), &t); // ldr r0, [sp]
		cost += p + ns + _rowLdm1(cpu, gba, GS_ROM(0x080209B0u), src0, cycles + cost, &t); // ldmia r0!, {r4}
		cost += p; // adds
		cost += p + ns + _stall(cpu, memory, GS_ROM(0x080209B4u), _rowStrWait(memory, sp), &t); // str r3, [sp]
		cost += p + ns + _stall(cpu, memory, GS_ROM(0x080209B6u), _rowLdrWait(memory, sp + 4), &t); // ldr r0, [sp, #4]
		cost += p + ns + _rowLdm1(cpu, gba, GS_ROM(0x080209B8u), src1, cycles + cost, &t); // ldmia r0!, {r1}
		cost += 2 * p; // adds, movs
		cost += p + ns + _stall(cpu, memory, GS_ROM(0x080209BEu), _rowStrWait(memory, sp + 4), &t); // str r3, [sp, #4]
		cost += 2 * p + branch; // cmp; bge (taken or the b after the shift)
		cost += 2 * p + 1; // mov; lsrs/lsls by register
		if ((int32_t) r[6] < 0) {
			cost += p; // the b's own prefetch
		}
		t = 0;
		cost += p + ns + romWait; // ldr r5, [pc, #52]
		cost += p; // movs r0, #7
		int32_t costA = cost; // up to the nibble loop's head
		// The nibble loop, as gsTryNibbleJump.
		uint32_t n4 = _rowSrcLoad(gba, src0), n1 = _rowSrcLoad(gba, src1);
		uint32_t word4 = n4, word1 = n1;
		uint32_t amount;
		bool carry = true; // cmp r6, #0's, when the shift is by 0
		if ((int32_t) r[6] < 0) {
			amount = r[8] & 0xFF;
			if (amount) {
				carry = amount <= 32 ? (n4 >> (amount - 1)) & 1 : 0;
			}
			n4 = amount < 32 ? n4 >> amount : 0;
		} else {
			amount = r[14] & 0xFF;
			if (amount) {
				carry = amount <= 32 ? (n4 >> (32 - amount)) & 1 : 0;
			}
			n4 = amount < 32 ? n4 << amount : 0;
		}
		uint32_t shifted4 = n4;
		uint32_t m2 = 0, m3 = r3;
		uint32_t innerJump = 0;
		int k;
		for (k = 7; k >= 0; --k) {
			bool low = n4 <= literal;
			cost += (low ? 10 : 11) * p + branch + (k ? branch : 0);
			m3 = (low ? n1 : n4) >> 28;
			m2 = (m2 << 4) + m3;
			n4 <<= 4;
			n1 <<= 4;
			innerJump = low ? GS_ROM(0x080209D8u) : GS_ROM(0x080209DAu);
		}
		cost += p + ns + _stall(cpu, memory, GS_ROM(0x080209EAu),
		                        vramOut ? _rowVramWait(cpu, gba, cycles + cost, false) : _rowStm1Wait(memory, r7),
		                        &t); // stmia r7!, {r2}
		uint32_t nip = ip + 1;
		bool more = (int32_t) nip <= 7; // cmp r3, #7; ble
		cost += 4 * p + p + (more ? branch : 0);
		if (cycles + cost > cpu->nextEvent) {
			if (cycles + costA <= cpu->nextEvent) {
				// Only up to the nibble loop's head: gsTryNibbleJump and
				// gsTryNibbleTailJump go on from there.
				_rowStore(memory, sp, src0 + 4);
				_rowStore(memory, sp + 4, src1 + 4);
				r0 = 7;
				r1 = word1;
				r2 = 0;
				r3 = (int32_t) r[6] < 0 ? r[8] : src1 + 4;
				r4 = shifted4;
				r5 = literal;
				cycles += costA;
				partCarry = carry;
				partJump = (int32_t) r[6] < 0 ? GS_ROM(0x080209CAu) : GS_ROM(0x080209C6u);
				partial = true;
				(void) word4;
			}
			break;
		}
		// Committed.
		_rowStore(memory, sp, src0 + 4);
		_rowStore(memory, sp + 4, src1 + 4);
		if (vramOut) {
			uint32_t a = r7 & 0x0001FFFC, old;
			LOAD_32(old, a, gba->video.vram);
			if (old != m2) {
				STORE_32(m2, a, gba->video.vram);
				gba->video.renderer->writeVRAM(gba->video.renderer, a + 2);
				gba->video.renderer->writeVRAM(gba->video.renderer, a);
			}
		} else {
			_rowStore(memory, r7, m2);
		}
		r0 = (uint32_t) -1;
		r1 = n1;
		r2 = 1;
		r3 = nip;
		r4 = n4;
		r5 = literal;
		r7 += 4;
		ip = nip;
		jump = innerJump;
		last = more ? 0 : t;
		done = !more;
		cycles += cost;
		++rows;
	}
	if (!rows && !partial) {
		return false;
	}
	r[0] = r0;
	r[1] = r1;
	r[2] = r2;
	r[3] = r3;
	r[4] = r4;
	r[5] = r5;
	r[7] = r7;
	r[12] = ip;
	if (partial) {
		// movs r0, #7 after the shift (C) and cmp r6, #0 (V).
		cpu->cpsr.n = 0;
		cpu->cpsr.z = 0;
		cpu->cpsr.c = partCarry;
		cpu->cpsr.v = 0;
		cpu->cycles = cycles;
		_thumbLeave(cpu, gba, GS_NIB_HD, false, 0, partJump);
		gsNibbleRows += rows;
		++gsNibbleRowParts;
		return true;
	}
	// cmp r3, #7
	uint32_t d = r3 - 7;
	cpu->cpsr.n = d >> 31;
	cpu->cpsr.z = !d;
	cpu->cpsr.c = r3 >= 7;
	cpu->cpsr.v = ((r3 ^ 7) & (r3 ^ d)) >> 31;
	cpu->cycles = cycles;
	_thumbLeave(cpu, gba, done ? GS_NIBROW_EXIT : GS_NIBROW_HD, !done, last, jump);
	gsNibbleRows += rows;
	return true;
}

/* Three battle-effect particle loops the particle decoder above doesn't
 * know (28-byte particles from r5, life at +24), whole skipped passes:
 *   A 0x080E29A4: ldr r3, [r5, #24]; cmp r3, #0; bne skip (life != 0 skips)
 *     skip: movs r3, #128; adds r1, #1; lsls r3, r3, #3; adds r5, #28;
 *           cmp r1, r3; bne hd                       (1024 particles)
 *   B 0x080E2F78 / 0x080E2FE8: ldr r0, [r5, #24]; cmp r0, #0; ble skip
 *     skip: ldr r7, [sp, #128]; movs r0, #128; adds r7, #1;
 *           lsls r0, r0, #2 / #3; adds r5, #28; str r7, [sp, #128];
 *           cmp r7, r0; bne hd                       (512 / 1024)
 * A particle that isn't skipped goes back to the interpreter at the head.
 * Costs like the slot scan: 1 + S16 an instruction, loads and the store
 * through the prefetch stall, taken branches 2 + N16 + S16 more.
 */
struct GsDeadLoop {
	uint32_t hd, skip, exit;
	bool counterOnStack; // B
	uint32_t limit;
	uint16_t hdOps[3];
	uint16_t skipOps[8];
	int nSkip;
};

static const struct GsDeadLoop gsDeadLoops[] = {
	{ 0x080E29A4u, 0x080E29F2u, 0x080E29FEu, false, 1024, { 0x69AB, 0x2B00, 0xD123 },
	  { 0x2380, 0x3101, 0x00DB, 0x351C, 0x4299, 0xD1D2 }, 6 },
	{ 0x080E2F78u, 0x080E2FD4u, 0x080E2FE4u, true, 512, { 0x69A8, 0x2800, 0xDD2A },
	  { 0x9F20, 0x2080, 0x3701, 0x0080, 0x351C, 0x9720, 0x4287, 0xD1C9 }, 8 },
	{ 0x080E2FE8u, 0x080E302Au, 0x080E303Au, true, 1024, { 0x69A8, 0x2800, 0xDD1D },
	  { 0x9F20, 0x2080, 0x3701, 0x00C0, 0x351C, 0x9720, 0x4287, 0xD1D6 }, 8 },
};

unsigned gsDeadPasses = 0;

static bool _deadCodeOk(struct GBA* gba, int k) {
	static const void* checkedRom;
	static int8_t ok[3];
	if (checkedRom != gsRomKey) {
		checkedRom = gsRomKey;
		memset(ok, 0, sizeof(ok));
	}
	if (ok[k]) {
		return ok[k] > 0;
	}
	// Through volatile pointers so GCC can't fold table - address literals
	// (see _nibRowCodeOk).
	const struct GsDeadLoop* volatile l = &gsDeadLoops[k];
	bool good = true;
	int i;
	uint16_t op;
	for (i = 0; i < 3 && good; ++i) {
		good = _romHalf(gba, GS_ROM(l->hd) + i * 2, &op) && op == l->hdOps[i];
	}
	for (i = 0; i < l->nSkip && good; ++i) {
		good = _romHalf(gba, GS_ROM(l->skip) + i * 2, &op) && op == l->skipOps[i];
	}
	ok[k] = good ? 1 : -1;
	return good;
}

// Called (arm.c) with ARM_PC one halfword past one of the heads.
__attribute__((noinline)) bool gsTryDeadScanJump(struct ARMCore* cpu) {
	GS_NAT_GATE(11);
	uint32_t hd = cpu->gprs[ARM_PC] - WORD_SIZE_THUMB;
	int k;
	for (k = 0; k < 3 && GS_ROM(gsDeadLoops[k].hd) != hd; ++k) {
	}
	struct GBA* gba = (struct GBA*) cpu->master;
	struct GBAMemory* memory = &gba->memory;
	if (k == 3 || !gsHleParticleEnabled || cpu->memory.load32 != GBALoad32 || cpu->memory.store32 != GBAStore32 ||
	    memory->activeRegion < GBA_REGION_ROM0 || !gsPlainBranches(cpu) || !_deadCodeOk(gba, k)) {
		return false;
	}
	const struct GsDeadLoop* l = &gsDeadLoops[k];
	int32_t p = 1 + cpu->memory.activeSeqCycles16;
	int32_t branch = 2 + cpu->memory.activeNonseqCycles16 + cpu->memory.activeSeqCycles16;
	int32_t ns = cpu->memory.activeNonseqCycles16 - cpu->memory.activeSeqCycles16;
	uint32_t* r = (uint32_t*) cpu->gprs;
	uint32_t r5 = r[5];
	uint32_t count = l->counterOnStack ? 0 : r[1];
	uint32_t slot = r[ARM_SP] + 128;
	if (l->counterOnStack) {
		if (!_rowRam(slot) || (slot & 3)) {
			return false;
		}
		count = _rowLoad(memory, slot);
	}
	uint32_t last = memory->lastPrefetchedPc;
	int32_t cycles = cpu->cycles;
	unsigned passes = 0;
	bool more = true;
	while (more) {
		uint32_t at = r5 + 24;
		if (!_rowRam(at) || (at & 3)) {
			break;
		}
		int32_t life = _rowLoad(memory, at);
		if (l->counterOnStack ? life > 0 : life == 0) {
			break; // a particle to process
		}
		uint32_t t = last;
		int32_t cost = 3 * p + ns + branch + _stall(cpu, memory, hd + 4, _rowLdrWait(memory, at), &t);
		t = 0; // the head's branch to the skip
		uint32_t next = count + 1;
		more = next != l->limit;
		if (l->counterOnStack) {
			cost += 8 * p + 2 * ns + _stall(cpu, memory, GS_ROM(l->skip) + 4, _rowLdrWait(memory, slot), &t) +
			        _stall(cpu, memory, GS_ROM(l->skip) + 14, _rowStrWait(memory, slot), &t);
		} else {
			cost += 6 * p;
		}
		if (more) {
			cost += branch;
		}
		if (cycles + cost > cpu->nextEvent) {
			more = true;
			break;
		}
		if (l->counterOnStack) {
			_rowStore(memory, slot, next);
		}
		count = next;
		r5 += 28;
		last = more ? 0 : t;
		cycles += cost;
		++passes;
	}
	if (!passes) {
		return false;
	}
	r[5] = r5;
	if (l->counterOnStack) {
		r[0] = l->limit;
		r[7] = count;
	} else {
		r[3] = l->limit;
		r[1] = count;
	}
	// cmp counter, limit
	uint32_t d = count - l->limit;
	cpu->cpsr.n = d >> 31;
	cpu->cpsr.z = !d;
	cpu->cpsr.c = count >= l->limit;
	cpu->cpsr.v = ((count ^ l->limit) & (count ^ d)) >> 31;
	cpu->cycles = cycles;
	_thumbLeave(cpu, gba, more ? hd : GS_ROM(l->exit), more, last, GS_ROM(l->skip));
	gsDeadPasses += passes;
	return true;
}

/* The row's tail from 0x080209E6 (after the nibble loop), for rows the
 * row native only ran partly: stmia r7!, {r2}; movs r2, #1; add ip, r2;
 * mov r3, ip; cmp r3, #7; ble 0x080209AA. Whole, when it ends by the next
 * event; the next row is then gsTryNibbleRowJump's.
 */
#define GS_NIBTAIL_PC GS_ROM(0x080209E6u)

// Called (arm.c) with ARM_PC one halfword past 0x080209E6.
__attribute__((noinline)) bool gsTryNibbleTailJump(struct ARMCore* cpu) {
	GS_NAT_GATE(12);
	struct GBA* gba = (struct GBA*) cpu->master;
	struct GBAMemory* memory = &gba->memory;
	if (!gsHleParticleEnabled || cpu->memory.storeMultiple != GBAStoreMultiple || memory->activeRegion < GBA_REGION_ROM0 ||
	    !gsPlainBranches(cpu) || !_nibRowCodeOk(gba)) {
		return false;
	}
	uint32_t* r = (uint32_t*) cpu->gprs;
	uint32_t r7 = r[7];
	bool vramOut = _rowVram(r7);
	if (!_rowRam(r7) && !vramOut) {
		return false;
	}
	int32_t p = 1 + cpu->memory.activeSeqCycles16;
	int32_t branch = 2 + cpu->memory.activeNonseqCycles16 + cpu->memory.activeSeqCycles16;
	int32_t ns = cpu->memory.activeNonseqCycles16 - cpu->memory.activeSeqCycles16;
	int32_t cycles = cpu->cycles;
	uint32_t t = memory->lastPrefetchedPc;
	int32_t cost = p + ns +
	               _stall(cpu, memory, GS_ROM(0x080209EAu),
	                      vramOut ? _rowVramWait(cpu, gba, cycles, false) : _rowStm1Wait(memory, r7), &t);
	uint32_t nip = r[12] + 1;
	bool more = (int32_t) nip <= 7;
	cost += 5 * p + (more ? branch : 0);
	if (cycles + cost > cpu->nextEvent) {
		return false;
	}
	uint32_t value = r[2];
	if (vramOut) {
		uint32_t a = r7 & 0x0001FFFC, old;
		LOAD_32(old, a, gba->video.vram);
		if (old != value) {
			STORE_32(value, a, gba->video.vram);
			gba->video.renderer->writeVRAM(gba->video.renderer, a + 2);
			gba->video.renderer->writeVRAM(gba->video.renderer, a);
		}
	} else {
		_rowStore(memory, r7, value);
	}
	r[7] = r7 + 4;
	r[2] = 1;
	r[12] = nip;
	r[3] = nip;
	// cmp r3, #7
	uint32_t d = nip - 7;
	cpu->cpsr.n = d >> 31;
	cpu->cpsr.z = !d;
	cpu->cpsr.c = nip >= 7;
	cpu->cpsr.v = ((nip ^ 7) & (nip ^ d)) >> 31;
	cpu->cycles = cycles + cost;
	_thumbLeave(cpu, gba, more ? GS_NIBROW_HD : GS_NIBROW_EXIT, more, t, 0);
	++gsNibbleTails;
	return true;
}

/* Whole Thumb ROM functions and loops of the battle effects run natively.
 * Costs as ThumbStep charges them: 1 + S16 an instruction, N-S more for
 * loads, stores and muls (whose waits go through GBAMemoryStall, its
 * prefetch state chained in `last`), ROM data loads their wait with no
 * stall, taken branches ThumbWritePC's 2 + N16 + S16. A call's cost is
 * totalled before anything is written, so one that would not end by the
 * next event is left to the interpreter.
 */
struct GsThumb {
	struct ARMCore* cpu;
	struct GBAMemory* mem;
	int32_t p, ns, branch;
	int32_t cost;
	uint32_t last, jump;
	bool n, z, c, v;
};

static void _tBegin(struct GsThumb* t, struct ARMCore* cpu, struct GBAMemory* mem) {
	t->cpu = cpu;
	t->mem = mem;
	t->p = 1 + cpu->memory.activeSeqCycles16;
	t->branch = 2 + cpu->memory.activeNonseqCycles16 + cpu->memory.activeSeqCycles16;
	t->ns = cpu->memory.activeNonseqCycles16 - cpu->memory.activeSeqCycles16;
	t->cost = 0;
	t->last = mem->lastPrefetchedPc;
	t->jump = 0;
	t->n = cpu->cpsr.n;
	t->z = cpu->cpsr.z;
	t->c = cpu->cpsr.c;
	t->v = cpu->cpsr.v;
}

// Plain memory handlers, ROM code and plain branches, as the costs assume.
static bool _tUsable(struct ARMCore* cpu, struct GBA* gba) {
	return gsHleParticleEnabled && cpu->memory.load32 == GBALoad32 && cpu->memory.store32 == GBAStore32 &&
	       cpu->memory.load16 == GBALoad16 && cpu->memory.store16 == GBAStore16 && cpu->memory.load8 == GBALoad8 &&
	       cpu->memory.store8 == GBAStore8 && cpu->memory.loadMultiple == GBALoadMultiple &&
	       cpu->memory.storeMultiple == GBAStoreMultiple && gba->memory.activeRegion >= GBA_REGION_ROM0 &&
	       gsPlainBranches(cpu);
}

static inline void _tOp(struct GsThumb* t) {
	t->cost += t->p;
}

static inline void _tBr(struct GsThumb* t, bool taken, uint32_t target) {
	t->cost += t->p;
	if (taken) {
		t->cost += t->branch;
		t->last = 0;
		t->jump = target;
	}
}

// A load, store, ldm/stm or mul at `pc` whose GBAFast* (or multiplier) wait
// goes through the stall.
static inline void _tMem(struct GsThumb* t, uint32_t pc, int32_t wait) {
	t->cost += t->p + t->ns + _stall(t->cpu, t->mem, pc + 4, wait, &t->last);
}

static inline void _tRomData(struct GsThumb* t, int32_t wait) {
	t->cost += t->p + t->ns + wait;
}

static inline uint32_t _tNZ(struct GsThumb* t, uint32_t d) {
	t->n = d >> 31;
	t->z = !d;
	return d;
}

static inline uint32_t _tAdds(struct GsThumb* t, uint32_t m, uint32_t n) {
	uint32_t d = m + n;
	t->c = d < m;
	t->v = (~(m ^ n) & (m ^ d)) >> 31;
	return _tNZ(t, d);
}

static inline uint32_t _tSubs(struct GsThumb* t, uint32_t m, uint32_t n) {
	uint32_t d = m - n;
	t->c = m >= n;
	t->v = ((m ^ n) & (m ^ d)) >> 31;
	return _tNZ(t, d);
}

// Immediate shifts, 1-31.
static inline uint32_t _tLsl(struct GsThumb* t, uint32_t x, int s) {
	t->c = (x >> (32 - s)) & 1;
	return _tNZ(t, x << s);
}

static inline uint32_t _tLsr(struct GsThumb* t, uint32_t x, int s) {
	t->c = (x >> (s - 1)) & 1;
	return _tNZ(t, x >> s);
}

static inline uint32_t _tAsr(struct GsThumb* t, uint32_t x, int s) {
	t->c = ((int32_t) x >> (s - 1)) & 1;
	return _tNZ(t, (uint32_t) ((int32_t) x >> s));
}

static inline bool _tGe(const struct GsThumb* t) {
	return t->n == t->v;
}

static inline bool _tLe(const struct GsThumb* t) {
	return t->z || t->n != t->v;
}

static void _tFlagsOut(const struct GsThumb* t, struct ARMCore* cpu) {
	cpu->cpsr.n = t->n;
	cpu->cpsr.z = t->z;
	cpu->cpsr.c = t->c;
	cpu->cpsr.v = t->v;
}

// A function's closing bx to `target` (Thumb or ARM, any region), run as
// the BX handler does from cpu->cycles = `start`: _ARMSetMode (ending the
// run loop's slice on a switch), the write-back and its refill cost.
static void _tBxLeave(struct ARMCore* cpu, int32_t start, uint32_t target) {
	cpu->cycles = start;
	int32_t cycles = 1 + cpu->memory.activeSeqCycles16;
	_ARMSetMode(cpu, target & 1);
	cpu->gprs[ARM_PC] = target & 0xFFFFFFFE;
	if (cpu->executionMode == MODE_THUMB) {
		cycles += ThumbWritePC(cpu);
	} else {
		cycles += ARMWritePC(cpu);
	}
	cpu->cycles += cycles;
}

static int32_t _tLdmWait(struct GBAMemory* memory, uint32_t address, int count) {
	if ((address >> BASE_OFFSET) == GBA_REGION_IWRAM) {
		return memory->waitstatesSeq32[GBA_REGION_IWRAM] - memory->waitstatesNonseq32[GBA_REGION_IWRAM] + count + 1;
	}
	int32_t seq = memory->waitstatesSeq32[GBA_REGION_EWRAM];
	return seq - memory->waitstatesNonseq32[GBA_REGION_EWRAM] + count * (seq + 1) + 1;
}

static int32_t _tStmWait(struct GBAMemory* memory, uint32_t address, int count) {
	int region = address >> BASE_OFFSET;
	int32_t seq = region == GBA_REGION_IWRAM ? 0 : memory->waitstatesSeq32[GBA_REGION_EWRAM];
	return memory->waitstatesSeq32[region] - memory->waitstatesNonseq32[region] + count * (seq + 1);
}

static inline int32_t _tLoad8Wait(struct GBAMemory* memory, uint32_t address) {
	return 2 + ((address >> BASE_OFFSET) == GBA_REGION_IWRAM ? 0 : memory->waitstatesNonseq16[GBA_REGION_EWRAM]);
}

static inline int32_t _tStore8Wait(struct GBAMemory* memory, uint32_t address) {
	return 1 + ((address >> BASE_OFFSET) == GBA_REGION_IWRAM ? 0 : memory->waitstatesNonseq16[GBA_REGION_EWRAM]);
}

static inline uint8_t* _tByte(struct GBAMemory* memory, uint32_t address) {
	if ((address >> BASE_OFFSET) == GBA_REGION_IWRAM) {
		return (uint8_t*) memory->iwram + (address & (GBA_SIZE_IWRAM - 1));
	}
	return (uint8_t*) memory->wram + (address & (GBA_SIZE_EWRAM - 1));
}

// Two stacked words below sp (a push of two registers, popped one by one).
static bool _tStack2(uint32_t sp) {
	return !(sp & 3) && _rowRam(sp - 8) && _rowRam(sp - 1);
}

static bool _tRomWord(struct GBA* gba, uint32_t address, uint32_t* value) {
	uint16_t lo, hi;
	if (!_romHalf(gba, address, &lo) || !_romHalf(gba, address + 2, &hi)) {
		return false;
	}
	*value = lo | ((uint32_t) hi << 16);
	return true;
}

/* A battle particle's physics step at 0x080E7108 (r0 particle: x, y at 0, 4,
 * velocity at 12, 16; r1 damping, r2 gravity), ~46K calls in the recording:
 *   push {r5, lr}; adds r4, r0, #0; ldr r3, [r4]; ldr r0, [r4, #12];
 *   adds r3, r3, r0; adds r5, r1, #0; str r3, [r4]; ldr r1, [r4, #16];
 *   ldr r3, [r4, #4]; adds r3, r3, r1; str r3, [r4, #4]; adds r3, r5, #0;
 *   muls r3, r0; adds r1, r1, r2; str r1, [r4, #16]; cmp r3, #0; bge +0;
 *   adds r3, #63; muls r1, r5; asrs r3, r3, #6; str r3, [r4, #12];
 *   cmp r1, #0; bge +0; adds r1, #63; asrs r3, r1, #6; str r3, [r4, #16];
 *   pop {r5}; pop {r0}; bx r0
 */
#define GS_PHYS_PC GS_ROM(0x080E7108u)

unsigned gsPhysCalls = 0;

static bool _physCodeOk(struct GBA* gba) {
	static const void* checkedRom;
	static bool ok;
	if (checkedRom == gsRomKey) {
		return ok;
	}
	checkedRom = gsRomKey;
	ok = _romSig(gba, GS_PHYS_PC, 29, 0xDD2DC515u);
	return ok;
}

// Called (arm.c) with ARM_PC one halfword past the entry.
__attribute__((noinline)) bool gsTryPhysJump(struct ARMCore* cpu) {
	GS_NAT_GATE(13);
	struct GBA* gba = (struct GBA*) cpu->master;
	struct GBAMemory* memory = &gba->memory;
	if (!_tUsable(cpu, gba) || !_physCodeOk(gba)) {
		return false;
	}
	uint32_t* r = (uint32_t*) cpu->gprs;
	uint32_t sp = r[ARM_SP], lr = r[ARM_LR], pt = r[0], k = r[1];
	if (!_tStack2(sp) || (pt + 20 > sp - 8 && pt < sp)) {
		return false;
	}
	uint32_t x, vx, vy, y;
	int32_t wx, wvx, wvy, wy;
	if (!_slotLoad(memory, pt, &x, &wx) || !_slotLoad(memory, pt + 12, &vx, &wvx) ||
	    !_slotLoad(memory, pt + 16, &vy, &wvy) || !_slotLoad(memory, pt + 4, &y, &wy)) {
		return false;
	}
	int32_t sw = _slotStoreWait(memory, pt);
	struct GsThumb t;
	_tBegin(&t, cpu, memory);
	_tMem(&t, GS_ROM(0x080E7108u), _tStmWait(memory, sp - 8, 2)); // push {r5, lr}
	_tAdds(&t, pt, 0);
	_tOp(&t);
	_tMem(&t, GS_ROM(0x080E710Cu), wx);
	_tMem(&t, GS_ROM(0x080E710Eu), wvx);
	x = _tAdds(&t, x, vx);
	_tOp(&t);
	_tAdds(&t, k, 0);
	_tOp(&t);
	_tMem(&t, GS_ROM(0x080E7114u), sw);
	_tMem(&t, GS_ROM(0x080E7116u), wvy);
	_tMem(&t, GS_ROM(0x080E7118u), wy);
	y = _tAdds(&t, y, vy);
	_tOp(&t);
	_tMem(&t, GS_ROM(0x080E711Cu), sw);
	_tAdds(&t, k, 0);
	_tOp(&t);
	uint32_t r3 = _tNZ(&t, k * vx); // muls r3, r0
	_tMem(&t, GS_ROM(0x080E7120u), _smulWait(k));
	uint32_t r1 = _tAdds(&t, vy, r[2]);
	_tOp(&t);
	uint32_t vy2 = r1;
	_tMem(&t, GS_ROM(0x080E7124u), sw);
	_tSubs(&t, r3, 0);
	_tOp(&t);
	bool ge = _tGe(&t);
	_tBr(&t, ge, GS_ROM(0x080E712Cu));
	if (!ge) {
		r3 = _tAdds(&t, r3, 63);
		_tOp(&t);
	}
	uint32_t m1 = r1;
	r1 = _tNZ(&t, r1 * k); // muls r1, r5
	_tMem(&t, GS_ROM(0x080E712Cu), _smulWait(m1));
	uint32_t vx2 = _tAsr(&t, r3, 6);
	_tOp(&t);
	_tMem(&t, GS_ROM(0x080E7130u), sw);
	_tSubs(&t, r1, 0);
	_tOp(&t);
	ge = _tGe(&t);
	_tBr(&t, ge, GS_ROM(0x080E7138u));
	if (!ge) {
		r1 = _tAdds(&t, r1, 63);
		_tOp(&t);
	}
	r3 = _tAsr(&t, r1, 6);
	_tOp(&t);
	_tMem(&t, GS_ROM(0x080E713Au), sw);
	_tMem(&t, GS_ROM(0x080E713Cu), _tLdmWait(memory, sp - 8, 1)); // pop {r5}
	_tMem(&t, GS_ROM(0x080E713Eu), _tLdmWait(memory, sp - 4, 1)); // pop {r0}
	// The closing bx r0 runs where the interpreter would, so it only has to start
	// before the next event.
	if (cpu->cycles + t.cost >= cpu->nextEvent) {
		return false;
	}
	_slotStore(memory, sp - 8, r[5]);
	_slotStore(memory, sp - 4, lr);
	_slotStore(memory, pt, x);
	_slotStore(memory, pt + 4, y);
	_slotStore(memory, pt + 16, vy2);
	_slotStore(memory, pt + 12, vx2);
	_slotStore(memory, pt + 16, r3);
	r[0] = lr;
	r[1] = r1;
	r[3] = r3;
	r[4] = pt;
	_tFlagsOut(&t, cpu);
	_tBxLeave(cpu, cpu->cycles + t.cost, lr);
	++gsPhysCalls;
	return true;
}

/* The sine / cosine at 0x08002322 / 0x0800231C (angle in r0, 16 bits a
 * turn; the cosine adds 0x4000 and runs on into the sine), ~80K calls: a
 * quarter-wave halfword table at 0x08002344 read from ROM, the zero-index
 * case at 0x0800230C. Leaf code ending in bx lr.
 */
#define GS_COS_PC GS_ROM(0x0800231Cu)
#define GS_SIN_PC GS_ROM(0x08002322u)

unsigned gsSinCalls = 0;

static bool _sinCodeOk(struct GBA* gba) {
	static const void* checkedRom;
	static bool ok;
	if (checkedRom == gsRomKey) {
		return ok;
	}
	checkedRom = gsRomKey;
	ok = _romSig(gba, GS_ROM(0x0800230Cu), 8, 0x3B909E61u) && _romSig(gba, GS_COS_PC, 20, 0xBF7FDDCAu);
	return ok;
}

// Called (arm.c) with ARM_PC one halfword past either entry.
__attribute__((noinline)) bool gsTrySinJump(struct ARMCore* cpu) {
	GS_NAT_GATE(14);
	struct GBA* gba = (struct GBA*) cpu->master;
	struct GBAMemory* memory = &gba->memory;
	uint32_t entry = cpu->gprs[ARM_PC] - WORD_SIZE_THUMB;
	if (!_tUsable(cpu, gba) || !_sinCodeOk(gba)) {
		return false;
	}
	uint32_t* r = (uint32_t*) cpu->gprs;
	uint32_t lr = r[ARM_LR];
	struct GsThumb t;
	_tBegin(&t, cpu, memory);
	uint32_t r0 = r[0], r1 = r[1], r2 = r[2], r3 = r[3];
	if (entry == GS_COS_PC) {
		r1 = _tNZ(&t, 64); // movs r1, #64
		_tOp(&t);
		r1 = _tLsl(&t, r1, 8);
		_tOp(&t);
		r0 = _tAdds(&t, r0, r1);
		_tOp(&t);
	}
	r0 = _tAdds(&t, r0, 32);
	_tOp(&t);
	r1 = _tLsl(&t, r0, 18);
	_tOp(&t);
	r1 = _tLsr(&t, r1, 24);
	_tOp(&t);
	_tBr(&t, t.z, GS_ROM(0x0800230Cu));
	if (r1) {
		r2 = _tLsr(&t, r0, 15);
		_tOp(&t);
		bool cc = !t.c;
		_tBr(&t, cc, GS_ROM(0x08002334u));
		if (!cc) {
			r3 = _tNZ(&t, 128);
			_tOp(&t);
			r3 = _tLsl(&t, r3, 1);
			_tOp(&t);
			r1 = _tSubs(&t, r3, r1);
			_tOp(&t);
		}
		r1 = _tLsl(&t, r1, 1);
		_tOp(&t);
		r3 = GS_ROM(0x08002344u); // add r3, pc, #12
		_tOp(&t);
		uint16_t half;
		if (!_romHalf(gba, r3 + r1, &half)) {
			return false;
		}
		r0 = half;
		_tRomData(&t, memory->waitstatesNonseq16[(r3 + r1) >> BASE_OFFSET] + 2);
		r2 = _tLsr(&t, r2, 1);
		_tOp(&t);
		cc = !t.c;
		_tBr(&t, cc, GS_ROM(0x08002342u));
		if (!cc) {
			r0 = _tSubs(&t, 0, r0);
			_tOp(&t);
		}
	} else {
		r2 = _tLsr(&t, r0, 14);
		_tOp(&t);
		r0 = _tNZ(&t, 1);
		_tOp(&t);
		r0 = _tNZ(&t, r0 & r2);
		_tOp(&t);
		r0 = _tLsl(&t, r0, 16);
		_tOp(&t);
		r2 = _tLsr(&t, r2, 2);
		_tOp(&t);
		bool cc = !t.c;
		_tBr(&t, cc, GS_ROM(0x0800231Au));
		if (!cc) {
			r0 = _tSubs(&t, 0, r0);
			_tOp(&t);
		}
	}
	// The closing bx lr runs where the interpreter would, so it only has to start
	// before the next event.
	if (cpu->cycles + t.cost >= cpu->nextEvent) {
		return false;
	}
	r[0] = r0;
	r[1] = r1;
	r[2] = r2;
	r[3] = r3;
	_tFlagsOut(&t, cpu);
	_tBxLeave(cpu, cpu->cycles + t.cost, lr);
	++gsSinCalls;
	return true;
}

/* The game's random number generator at 0x080044B8 (~44K calls): seed =
 * seed * 0x41C64E6D + 0x3039 in RAM, returns bits 8-23:
 *   ldr r1, =seed; ldr r3, =mul; ldr r2, [r1]; adds r0, r2, #0; muls r0, r3;
 *   ldr r3, =add; adds r0, r0, r3; str r0, [r1]; lsls r0, r0, #8;
 *   lsrs r0, r0, #16; bx lr
 * (literal pool at 0x080044D0, read from ROM).
 */
#define GS_RAND_PC GS_ROM(0x080044B8u)

unsigned gsRandCalls = 0;

static bool _randCodeOk(struct GBA* gba) {
	static const void* checkedRom;
	static bool ok;
	if (checkedRom == gsRomKey) {
		return ok;
	}
	checkedRom = gsRomKey;
	ok = _romSig(gba, GS_RAND_PC, 11, 0x79D173FEu);
	return ok;
}

__attribute__((noinline)) bool gsTryRandJump(struct ARMCore* cpu) {
	GS_NAT_GATE(15);
	struct GBA* gba = (struct GBA*) cpu->master;
	struct GBAMemory* memory = &gba->memory;
	if (!_tUsable(cpu, gba) || !_randCodeOk(gba)) {
		return false;
	}
	uint32_t* r = (uint32_t*) cpu->gprs;
	uint32_t lr = r[ARM_LR];
	uint32_t at, mul, add, seed;
	int32_t wait;
	if (!_tRomWord(gba, GS_ROM(0x080044D0u), &at) || !_tRomWord(gba, GS_ROM(0x080044D4u), &mul) ||
	    !_tRomWord(gba, GS_ROM(0x080044D8u), &add) || !_slotLoad(memory, at, &seed, &wait)) {
		return false;
	}
	int32_t lit = memory->waitstatesNonseq32[GS_ROM(0x080044D0u) >> BASE_OFFSET] + 2;
	struct GsThumb t;
	_tBegin(&t, cpu, memory);
	_tRomData(&t, lit); // ldr r1, [pc, #20]
	_tRomData(&t, lit); // ldr r3, [pc, #24]
	_tMem(&t, GS_ROM(0x080044BCu), wait);
	uint32_t r0 = _tAdds(&t, seed, 0);
	_tOp(&t);
	r0 = _tNZ(&t, r0 * mul);
	_tMem(&t, GS_ROM(0x080044C0u), _smulWait(seed));
	_tRomData(&t, lit); // ldr r3, [pc, #20]
	r0 = _tAdds(&t, r0, add);
	_tOp(&t);
	uint32_t next = r0;
	_tMem(&t, GS_ROM(0x080044C6u), _slotStoreWait(memory, at));
	r0 = _tLsl(&t, r0, 8);
	_tOp(&t);
	r0 = _tLsr(&t, r0, 16);
	_tOp(&t);
	// The closing bx lr runs where the interpreter would, so it only has to start
	// before the next event.
	if (cpu->cycles + t.cost >= cpu->nextEvent) {
		return false;
	}
	_slotStore(memory, at, next);
	r[0] = r0;
	r[1] = at;
	r[2] = seed;
	r[3] = add;
	_tFlagsOut(&t, cpu);
	_tBxLeave(cpu, cpu->cycles + t.cost, lr);
	++gsRandCalls;
	return true;
}

/* A line drawn into a byte map of 8x8-pixel tiles (16 tiles a row) at fp,
 * keeping the larger of the byte there and the value at [sp, #36]; two
 * loops at 0x080D1728 (x major) and 0x080D17CE (y major), stepping r0 to
 * the end, r1 by the error term r9 (+ ip, carry bit, cleared by mask):
 *   X: lsrs r2, r0, #3; lsrs r3, r1, #3; lsls r2, r2, #4; adds r2, r2, r3;
 *      adds r3, r0, #0; ands r3, r4; lsls r2, r2, #3; adds r2, r2, r3;
 *      adds r3, r1, #0; ands r3, r4; lsls r2, r2, #3; mov r5, fp;
 *      adds r2, r2, r3; ldrb r3, [r5, r2]; ldr r5, [sp, #36]; cmp r3, r5;
 *      bge +2; mov r3, fp; strb r5, [r3, r2]; add r9, ip; mov r3, r9;
 *      mov r5, lr; ands r3, r5; cmp r3, #0; beq 2f; cmp r7, #0; ble +4;
 *      adds r1, #1; b +2; subs r1, #1; mov r2, r9; mov r3, r8; ands r2, r3;
 *      mov r9, r2; 2: adds r0, #1; cmp r0, r6; bne X; b 0x080D1818
 *   Y: the same with r0 / r1 swapped in the index, r5 the 7, fp copied to
 *      and [sp, #36] loaded into r6, r7 the carry bit, sl the direction
 *      (mov r6, sl; cmp r6, #0), lr the mask, r4 the end; it falls through
 *      to 0x080D1818.
 * Whole passes while they end by the next event, the last one too.
 */
#define GS_LINEX_HD GS_ROM(0x080D1728u)
#define GS_LINEY_HD GS_ROM(0x080D17CEu)
#define GS_LINE_EXIT GS_ROM(0x080D1818u)

unsigned gsLinePasses = 0;

static bool _lineCodeOk(struct GBA* gba, bool y) {
	static const void* checkedRom;
	static int8_t ok[2];
	if (checkedRom != gsRomKey) {
		checkedRom = gsRomKey;
		ok[0] = ok[1] = 0;
	}
	if (ok[y]) {
		return ok[y] > 0;
	}
	bool good = y ? _romSig(gba, GS_LINEY_HD, 37, 0xF9163BA4u) : _romSig(gba, GS_LINEX_HD, 38, 0xB779E32Bu);
	ok[y] = good ? 1 : -1;
	return good;
}

// Called (arm.c) with ARM_PC one halfword past either head.
__attribute__((noinline)) bool gsTryLineJump(struct ARMCore* cpu) {
	GS_NAT_GATE(16);
	struct GBA* gba = (struct GBA*) cpu->master;
	struct GBAMemory* memory = &gba->memory;
	uint32_t hd = cpu->gprs[ARM_PC] - WORD_SIZE_THUMB;
	bool ym = hd == GS_LINEY_HD;
	if ((hd != GS_LINEX_HD && !ym) || !_tUsable(cpu, gba) || !_lineCodeOk(gba, ym)) {
		return false;
	}
	uint32_t* r = (uint32_t*) cpu->gprs;
	uint32_t sp = r[ARM_SP], fp = r[11];
	uint32_t limit;
	int32_t limitWait;
	if (!_slotLoad(memory, sp + 36, &limit, &limitWait)) {
		return false;
	}
	// Per loop: the 7, the carry bit, the mask, the end, the direction.
	uint32_t seven = ym ? r[5] : r[4];
	uint32_t bit = ym ? r[7] : r[14];
	uint32_t mask = ym ? r[14] : r[8];
	uint32_t end = ym ? r[4] : r[6];
	uint32_t dir = ym ? r[10] : r[7];
	// Offsets of the pass's instructions from the head.
	const uint32_t ldrbAt = 0x1A, ldrAt = 0x1C, strbAt = 0x24;
	uint32_t r0 = r[0], r1 = r[1], r2 = r[2], r3 = r[3], scratch = ym ? r[6] : r[5], r9 = r[9];
	int32_t cycles = cpu->cycles;
	struct GsThumb t;
	_tBegin(&t, cpu, memory);
	unsigned passes = 0;
	bool more = true;
	uint8_t pending[64];
	uint32_t pendingAt[64];
	int npending = 0;
	// A pass's state, committed when it fits.
	while (more) {
		struct GsThumb u = t;
		uint32_t a = ym ? r1 : r0, b = ym ? r0 : r1;
		uint32_t q0 = r0, q1 = r1, q2, q3, qs, q9 = r9;
		q2 = _tLsr(&u, a, 3);
		_tOp(&u);
		q3 = _tLsr(&u, b, 3);
		_tOp(&u);
		q2 = _tLsl(&u, q2, 4);
		_tOp(&u);
		q2 = _tAdds(&u, q2, q3);
		_tOp(&u);
		q3 = _tAdds(&u, a, 0);
		_tOp(&u);
		q3 = _tNZ(&u, q3 & seven);
		_tOp(&u);
		q2 = _tLsl(&u, q2, 3);
		_tOp(&u);
		q2 = _tAdds(&u, q2, q3);
		_tOp(&u);
		q3 = _tAdds(&u, b, 0);
		_tOp(&u);
		q3 = _tNZ(&u, q3 & seven);
		_tOp(&u);
		q2 = _tLsl(&u, q2, 3);
		_tOp(&u);
		_tOp(&u); // mov rS, fp
		q2 = _tAdds(&u, q2, q3);
		_tOp(&u);
		uint32_t at = fp + q2;
		if (!_rowRam(at) || npending == 64 || at - (sp + 36) < 4) {
			break;
		}
		// The byte as earlier passes of this call left it.
		uint8_t old = *_tByte(memory, at);
		int i;
		for (i = npending - 1; i >= 0; --i) {
			if (pendingAt[i] == at) {
				old = pending[i];
				break;
			}
		}
		q3 = old;
		_tMem(&u, hd + ldrbAt, _tLoad8Wait(memory, at));
		qs = limit;
		_tMem(&u, hd + ldrAt, limitWait);
		_tSubs(&u, q3, qs);
		_tOp(&u);
		bool ge = _tGe(&u);
		_tBr(&u, ge, hd + 0x26);
		bool store = !ge;
		if (store) {
			q3 = fp;
			_tOp(&u);
			_tMem(&u, hd + strbAt, _tStore8Wait(memory, at));
		}
		q9 += r[12]; // add r9, ip
		_tOp(&u);
		q3 = q9;
		_tOp(&u);
		if (!ym) {
			qs = bit; // mov r5, lr
			_tOp(&u);
		}
		q3 = _tNZ(&u, q3 & bit);
		_tOp(&u);
		_tSubs(&u, q3, 0);
		_tOp(&u);
		bool zero = u.z;
		_tBr(&u, zero, hd + 0x44);
		if (!zero) {
			if (ym) {
				qs = dir; // mov r6, sl
				_tOp(&u);
			}
			_tSubs(&u, dir, 0);
			_tOp(&u);
			bool le = _tLe(&u);
			_tBr(&u, le, hd + 0x3A);
			if (le) {
				q1 = _tSubs(&u, q1, 1);
				_tOp(&u);
			} else {
				q1 = _tAdds(&u, q1, 1);
				_tOp(&u);
				_tBr(&u, true, hd + 0x3C);
			}
			q2 = q9;
			_tOp(&u);
			q3 = mask;
			_tOp(&u);
			q2 = _tNZ(&u, q2 & q3);
			_tOp(&u);
			q9 = q2;
			_tOp(&u);
		}
		q0 = _tAdds(&u, q0, 1);
		_tOp(&u);
		_tSubs(&u, q0, end);
		_tOp(&u);
		more = !u.z;
		_tBr(&u, more, hd);
		if (!more && !ym) {
			_tBr(&u, true, GS_LINE_EXIT); // b 0x080D1818
		}
		if (cycles + u.cost > cpu->nextEvent) {
			more = true;
			break;
		}
		if (store) {
			pendingAt[npending] = at;
			pending[npending] = limit;
			++npending;
		}
		t = u;
		r0 = q0;
		r1 = q1;
		r2 = q2;
		r3 = q3;
		r9 = q9;
		scratch = qs;
		++passes;
	}
	if (!passes) {
		return false;
	}
	int i;
	for (i = 0; i < npending; ++i) {
		*_tByte(memory, pendingAt[i]) = pending[i];
	}
	r[0] = r0;
	r[1] = r1;
	r[2] = r2;
	r[3] = r3;
	r[9] = r9;
	if (ym) {
		r[6] = scratch;
	} else {
		r[5] = scratch;
	}
	_tFlagsOut(&t, cpu);
	cpu->cycles = cycles + t.cost;
	if (more) {
		_thumbLeave(cpu, gba, hd, true, 0, 0);
	} else if (!ym) {
		_thumbLeave(cpu, gba, GS_LINE_EXIT, true, 0, 0);
	} else {
		_thumbLeave(cpu, gba, GS_LINE_EXIT, false, t.last, t.jump);
	}
	gsLinePasses += passes;
	return true;
}

/* The text renderer's 8bpp-to-4bpp packer at 0x0801D082 (in place, one
 * 4bpp word from two 8bpp words a pass; ip = 0x0FF00FF0, r7 = 0x00FF00FF):
 *   ldr r1, [r5]; ldr r2, [r5, #4]; lsls r3, r1, #4; orrs r1, r3;
 *   lsrs r3, r2, #4; orrs r2, r3; mov r3, ip; ands r1, r3; ands r2, r7;
 *   lsls r3, r1, #8; orrs r1, r3; lsrs r3, r2, #8; orrs r2, r3;
 *   lsls r3, r1, #4; lsrs r3, r3, #16; lsls r2, r2, #16; orrs r3, r2;
 *   subs r4, #1; adds r5, #8; stmia r0!, {r3}; cmp r4, #0; bne hd
 * Whole passes while they end by the next event; loads and the store in
 * RAM only. Text windows spiked single frames (~9K instructions a frame).
 */
#define GS_PACK_HD GS_ROM(0x0801D082u)
#define GS_PACK_EXIT GS_ROM(0x0801D0AEu)

unsigned gsPackPasses = 0;

static bool _packCodeOk(struct GBA* gba) {
	static const void* checkedRom;
	static bool ok;
	if (checkedRom == gsRomKey) {
		return ok;
	}
	checkedRom = gsRomKey;
	ok = _romSig(gba, GS_PACK_HD, 22, 0xC3C170EAu);
	return ok;
}

// Called (arm.c) with ARM_PC one halfword past the head.
__attribute__((noinline)) bool gsTryPackJump(struct ARMCore* cpu) {
	GS_NAT_GATE(17);
	struct GBA* gba = (struct GBA*) cpu->master;
	struct GBAMemory* memory = &gba->memory;
	if (cpu->gprs[ARM_PC] != GS_PACK_HD + WORD_SIZE_THUMB || !_tUsable(cpu, gba) || !_packCodeOk(gba)) {
		return false;
	}
	uint32_t* r = (uint32_t*) cpu->gprs;
	uint32_t r0 = r[0], r1 = r[1], r2 = r[2], r3 = r[3], r4 = r[4], r5 = r[5];
	uint32_t ip = r[12], r7 = r[7];
	int32_t cycles = cpu->cycles;
	struct GsThumb t;
	_tBegin(&t, cpu, memory);
	unsigned passes = 0;
	bool more = true;
	while (more) {
		uint32_t a, b;
		int32_t wa, wb;
		if (!_slotLoad(memory, r5, &a, &wa) || !_slotLoad(memory, r5 + 4, &b, &wb) || !_rowRam(r0) || (r0 & 3)) {
			break;
		}
		struct GsThumb u = t;
		_tMem(&u, GS_PACK_HD, wa);
		_tMem(&u, GS_PACK_HD + 0x02, wb);
		uint32_t q3 = _tLsl(&u, a, 4);
		_tOp(&u);
		uint32_t q1 = _tNZ(&u, a | q3);
		_tOp(&u);
		q3 = _tLsr(&u, b, 4);
		_tOp(&u);
		uint32_t q2 = _tNZ(&u, b | q3);
		_tOp(&u);
		_tOp(&u); // mov r3, ip
		q1 = _tNZ(&u, q1 & ip);
		_tOp(&u);
		q2 = _tNZ(&u, q2 & r7);
		_tOp(&u);
		q3 = _tLsl(&u, q1, 8);
		_tOp(&u);
		q1 = _tNZ(&u, q1 | q3);
		_tOp(&u);
		q3 = _tLsr(&u, q2, 8);
		_tOp(&u);
		q2 = _tNZ(&u, q2 | q3);
		_tOp(&u);
		q3 = _tLsl(&u, q1, 4);
		_tOp(&u);
		q3 = _tLsr(&u, q3, 16);
		_tOp(&u);
		q2 = _tLsl(&u, q2, 16);
		_tOp(&u);
		q3 = _tNZ(&u, q3 | q2);
		_tOp(&u);
		uint32_t q4 = _tSubs(&u, r4, 1);
		_tOp(&u);
		uint32_t q5 = _tAdds(&u, r5, 8);
		_tOp(&u);
		_tMem(&u, GS_PACK_HD + 0x26, _tStmWait(memory, r0, 1));
		_tSubs(&u, q4, 0);
		_tOp(&u);
		bool taken = !u.z;
		_tBr(&u, taken, GS_PACK_HD);
		if (cycles + u.cost > cpu->nextEvent) {
			break;
		}
		_slotStore(memory, r0, q3);
		if ((r0 >> BASE_OFFSET) == GBA_REGION_IWRAM) {
			++gsIwramWriteGen;
		}
		r0 += 4;
		r1 = q1;
		r2 = q2;
		r3 = q3;
		r4 = q4;
		r5 = q5;
		t = u;
		++passes;
		more = taken;
	}
	if (!passes) {
		return false;
	}
	r[0] = r0;
	r[1] = r1;
	r[2] = r2;
	r[3] = r3;
	r[4] = r4;
	r[5] = r5;
	_tFlagsOut(&t, cpu);
	cpu->cycles = cycles + t.cost;
	if (more) {
		_thumbLeave(cpu, gba, GS_PACK_HD, true, 0, 0);
	} else {
		_thumbLeave(cpu, gba, GS_PACK_EXIT, false, t.last, t.jump);
	}
	gsPackPasses += passes;
	return true;
}

/* The window recolouring's nibble loop at 0x0801E16E (r4 the tile word
 * shifted down a nibble a pass, r5 = 15, r1 the nibble index, r0 the word
 * built; colour 14 takes r8's nibble, colour 1 ip's, others stay):
 *   adds r2, r4, #0; ands r2, r5; cmp r2, #14; bne A;
 *   lsls r2, r1, #2; adds r3, r5, #0; lsls r3, r2; mov r2, r8; b M;
 *   A: cmp r2, #1; bne K; lsls r2, r1, #2; adds r3, r5, #0; lsls r3, r2;
 *   mov r2, ip; M: ands r3, r2; orrs r0, r3; b N;
 *   K: lsls r3, r1, #2; lsls r2, r3; orrs r0, r2;
 *   N: adds r1, #1; lsrs r4, r4, #4; cmp r1, #7; ble hd
 * Registers only: whole passes while they end by the next event.
 */
#define GS_RECOL_HD GS_ROM(0x0801E16Eu)
#define GS_RECOL_EXIT GS_ROM(0x0801E1A0u)

unsigned gsRecolPasses = 0;

static bool _recolCodeOk(struct GBA* gba) {
	static const void* checkedRom;
	static bool ok;
	if (checkedRom == gsRomKey) {
		return ok;
	}
	checkedRom = gsRomKey;
	ok = _romSig(gba, GS_RECOL_HD, 25, 0x489CC0DFu);
	return ok;
}

// lsls rd, rs (register amount): ThumbLSL2, with its internal cycle.
static inline uint32_t _tLslReg(struct GsThumb* t, uint32_t x, uint32_t amount) {
	unsigned s = amount & 0xFF;
	if (s) {
		if (s < 32) {
			t->c = (x >> (32 - s)) & 1;
			x <<= s;
		} else {
			t->c = s > 32 ? 0 : x & 1;
			x = 0;
		}
	}
	t->cost += t->p + 1;
	return _tNZ(t, x);
}

// Called (arm.c) with ARM_PC one halfword past the head.
__attribute__((noinline)) bool gsTryRecolJump(struct ARMCore* cpu) {
	GS_NAT_GATE(18);
	struct GBA* gba = (struct GBA*) cpu->master;
	struct GBAMemory* memory = &gba->memory;
	if (cpu->gprs[ARM_PC] != GS_RECOL_HD + WORD_SIZE_THUMB || !_tUsable(cpu, gba) || !_recolCodeOk(gba)) {
		return false;
	}
	uint32_t* r = (uint32_t*) cpu->gprs;
	uint32_t r0 = r[0], r1 = r[1], r2 = r[2], r3 = r[3], r4 = r[4];
	uint32_t r5 = r[5], r8 = r[8], ip = r[12];
	int32_t cycles = cpu->cycles;
	struct GsThumb t;
	_tBegin(&t, cpu, memory);
	unsigned passes = 0;
	bool more = true;
	while (more) {
		struct GsThumb u = t;
		uint32_t q0 = r0, q1 = r1, q2, q3 = r3, q4 = r4;
		q2 = _tAdds(&u, q4, 0);
		_tOp(&u);
		q2 = _tNZ(&u, q2 & r5);
		_tOp(&u);
		_tSubs(&u, q2, 14);
		_tOp(&u);
		bool ne = !u.z;
		_tBr(&u, ne, GS_RECOL_HD + 0x12);
		bool mask = !ne;
		if (ne) {
			_tSubs(&u, q2, 1);
			_tOp(&u);
			ne = !u.z;
			_tBr(&u, ne, GS_RECOL_HD + 0x24);
			mask = !ne;
		}
		if (mask) {
			bool fourteen = q2 == 14;
			q2 = _tLsl(&u, q1, 2); // lsls r2, r1, #2 (r1 <= 7: never 0 shifted out)
			_tOp(&u);
			q3 = _tAdds(&u, r5, 0);
			_tOp(&u);
			q3 = _tLslReg(&u, q3, q2);
			q2 = fourteen ? r8 : ip;
			_tOp(&u);
			if (fourteen) {
				_tBr(&u, true, GS_RECOL_HD + 0x1E); // b M
			}
			q3 = _tNZ(&u, q3 & q2);
			_tOp(&u);
			q0 = _tNZ(&u, q0 | q3);
			_tOp(&u);
			_tBr(&u, true, GS_RECOL_HD + 0x2A); // b N
		} else {
			q3 = _tLsl(&u, q1, 2);
			_tOp(&u);
			q2 = _tLslReg(&u, q2, q3);
			q0 = _tNZ(&u, q0 | q2);
			_tOp(&u);
		}
		q1 = _tAdds(&u, q1, 1);
		_tOp(&u);
		q4 = _tLsr(&u, q4, 4);
		_tOp(&u);
		_tSubs(&u, q1, 7);
		_tOp(&u);
		bool le = _tLe(&u);
		_tBr(&u, le, GS_RECOL_HD);
		if (cycles + u.cost > cpu->nextEvent) {
			break;
		}
		r0 = q0;
		r1 = q1;
		r2 = q2;
		r3 = q3;
		r4 = q4;
		t = u;
		++passes;
		more = le;
	}
	if (!passes) {
		return false;
	}
	r[0] = r0;
	r[1] = r1;
	r[2] = r2;
	r[3] = r3;
	r[4] = r4;
	_tFlagsOut(&t, cpu);
	cpu->cycles = cycles + t.cost;
	if (more) {
		_thumbLeave(cpu, gba, GS_RECOL_HD, true, 0, 0);
	} else {
		_thumbLeave(cpu, gba, GS_RECOL_EXIT, false, t.last, t.jump);
	}
	gsRecolPasses += passes;
	return true;
}

/* The actor engine's per-frame update (walk B above, 0x0800C2D0): for each
 * of the 64 actor slots (0x70 bytes, r6) in use, it runs the actor's script
 * commands (a dispatch through the table at 0x08012E24, calling out via
 * 0x08007350), then its movement: speed from the velocity (two 16.16
 * multiplies, ARM code at 0x03000118, and a square root behind
 * bl 0x08004634), flags, position += velocity, next slot. On the world map
 * 49 slots are in use, ~44% of the interpreted instructions.
 * Here the Thumb code between those calls runs one instruction at a time,
 * with the Nereida loop's costs and from any of its PCs (after an event it
 * goes on where it stopped): from back in the dispatch loop (0x0800C34E) up
 * to the first multiply's bx, and from back from the square root (0x0800C634)
 * through the next slot's checks up to its dispatch call. The common path
 * only: anything else (a moving actor, the uncommon flags) is left to the
 * interpreter at that instruction. The ROM bytes are checked once.
 */
#define GS_ACT_SUM 0x13A273A0u

unsigned gsActorEntries = 0;
unsigned gsActorSteps = 0;

static bool _actCodeOk(struct GBA* gba) {
	static const void* checkedRom;
	static bool ok;
	if (checkedRom == gsRomKey) {
		return ok;
	}
	checkedRom = gsRomKey;
	ok = false;
	if (gsRomGame != GS_GAME_SPAIN || gba->memory.romSize < 0x0C858) {
		return false;
	}
	const uint8_t* rom = (const uint8_t*) gba->memory.rom;
	static const uint32_t ranges[][2] = {
		{ 0x0C2F0, 0x0C918 }, { 0x0C580, 0x0C588 }, { 0x0C854, 0x0C858 }, { 0x0CEA4, 0x0CED6 }, { 0x07350, 0x07352 },
	};
	uint32_t h = 0;
	size_t k;
	for (k = 0; k < sizeof(ranges) / sizeof(*ranges); ++k) {
		uint32_t i;
		for (i = ranges[k][0]; i < ranges[k][1]; ++i) {
			h = h * 31 + rom[i];
		}
	}
	ok = h == GS_ACT_SUM;
	return ok;
}

static uint32_t _nLoad16(struct GsNer* s, uint32_t address, uint32_t insn) {
	if (((address >> BASE_OFFSET) - GBA_REGION_EWRAM) > 1 || (address & 1)) {
		s->fail = true;
		return 0;
	}
	_nRamWait(s, address, insn, 2, false);
	uint16_t value;
	LOAD_16(value, 0, _nRam(s, address));
	return value;
}

static void _nStore16(struct GsNer* s, uint32_t address, uint32_t value, uint32_t insn) {
	if (((address >> BASE_OFFSET) - GBA_REGION_EWRAM) > 1 || (address & 1) || s->undo == 8) {
		s->fail = true;
		return;
	}
	_nRamWait(s, address, insn, 1, false);
	s->undoAddr[s->undo] = address & ~3;
	LOAD_32(s->undoVal[s->undo], 0, _nRam(s, address & ~3));
	++s->undo;
	STORE_16(value, 0, _nRam(s, address));
}

// Thumb push {mask} / pop {mask} on RAM: GBAFastStoreMultiple /
// GBAFastLoadMultiple's wait through the prefetch stall, N16 - S16 more.
static bool _nPush(struct GsNer* s, uint32_t mask, uint32_t insn) {
	int n = __builtin_popcount(mask);
	uint32_t address = s->r[ARM_SP] - 4 * n;
	uint32_t region = address >> BASE_OFFSET;
	if ((region - GBA_REGION_EWRAM) > 1 || (address & 3) || s->undo + n > 8) {
		s->fail = true;
		return false;
	}
	bool iwram = region == GBA_REGION_IWRAM;
	int seq = iwram ? 0 : s->mem->waitstatesSeq32[GBA_REGION_EWRAM];
	int32_t wait = s->mem->waitstatesSeq32[region] - s->mem->waitstatesNonseq32[region] + n * (seq + 1);
	s->cycles += s->p + s->ns + _stall(s->cpu, s->mem, insn + 4, wait, &s->last);
	uint32_t a = address;
	int i;
	for (i = 0; i < 16; ++i) {
		if (mask & (1u << i)) {
			uint8_t* p = _nRam(s, a);
			s->undoAddr[s->undo] = a;
			LOAD_32(s->undoVal[s->undo], 0, p);
			++s->undo;
			STORE_32(s->r[i], 0, p);
			a += 4;
		}
	}
	s->r[ARM_SP] = address;
	return true;
}

static bool _nPop(struct GsNer* s, uint32_t mask, uint32_t insn) {
	int n = __builtin_popcount(mask);
	uint32_t address = s->r[ARM_SP];
	uint32_t region = address >> BASE_OFFSET;
	if ((region - GBA_REGION_EWRAM) > 1 || (address & 3)) {
		s->fail = true;
		return false;
	}
	int32_t wait;
	if (region == GBA_REGION_IWRAM) {
		wait = s->mem->waitstatesSeq32[GBA_REGION_IWRAM] - s->mem->waitstatesNonseq32[GBA_REGION_IWRAM] + n;
	} else {
		int seq = s->mem->waitstatesSeq32[GBA_REGION_EWRAM];
		wait = seq - s->mem->waitstatesNonseq32[GBA_REGION_EWRAM] + n * (seq + 1);
	}
	++wait;
	s->cycles += s->p + s->ns + _stall(s->cpu, s->mem, insn + 4, wait, &s->last);
	uint32_t a = address;
	int i;
	for (i = 0; i < 16; ++i) {
		if (mask & (1u << i)) {
			LOAD_32(s->r[i], 0, _nRam(s, a));
			a += 4;
		}
	}
	s->r[ARM_SP] = a;
	return true;
}

// A word that may be in ROM (scripts, tables) or RAM.
static uint32_t _nLoadAny32(struct GsNer* s, uint32_t address, uint32_t insn) {
	uint32_t region = address >> BASE_OFFSET;
	if (region >= GBA_REGION_ROM0 && region <= GBA_REGION_ROM2_EX) {
		return _nRom32(s, address);
	}
	return _nLoad32(s, address, insn);
}

// The native's end, as the interpreter's own steps leave it.
static void _nerCommit(struct ARMCore* cpu, struct GsNer* s, uint32_t pc) {
	struct GBA* gba = (struct GBA*) cpu->master;
	memcpy(cpu->gprs, s->r, 15 * sizeof(s->r[0]));
	cpu->cpsr.n = s->n;
	cpu->cpsr.z = s->z;
	cpu->cpsr.c = s->c;
	cpu->cpsr.v = s->v;
	cpu->cycles = s->cycles;
	if (s->taken) {
		// After a taken branch (or bl): refill there as it would.
		cpu->gprs[ARM_PC] = pc;
		ThumbWritePC(cpu);
	} else {
		// Mid-sequence: the pipeline as the interpreter's own steps leave it,
		// the prefetch buffer where the last load left it.
		gba->memory.lastPrefetchedPc = s->last;
		if (s->jump) {
			gba->lastJump = s->jump;
		}
		LOAD_16(cpu->prefetch[0], pc & cpu->memory.activeMask, cpu->memory.activeRegion);
		LOAD_16(cpu->prefetch[1], (pc + WORD_SIZE_THUMB) & cpu->memory.activeMask, cpu->memory.activeRegion);
		cpu->gprs[ARM_PC] = pc + WORD_SIZE_THUMB;
	}
}

static void _nerStart(struct ARMCore* cpu, struct GsNer* s) {
	struct GBA* gba = (struct GBA*) cpu->master;
	s->cpu = cpu;
	s->mem = &gba->memory;
	memcpy(s->r, cpu->gprs, sizeof(s->r));
	s->n = cpu->cpsr.n;
	s->z = cpu->cpsr.z;
	s->c = cpu->cpsr.c;
	s->v = cpu->cpsr.v;
	s->cycles = cpu->cycles;
	s->last = gba->memory.lastPrefetchedPc;
	s->p = 1 + cpu->memory.activeSeqCycles16;
	s->branch = 2 + cpu->memory.activeNonseqCycles16 + cpu->memory.activeSeqCycles16;
	s->ns = cpu->memory.activeNonseqCycles16 - cpu->memory.activeSeqCycles16;
	s->fail = false;
	s->undo = 0;
	s->taken = false;
	s->jump = 0;
}

static bool _nerUsable(struct ARMCore* cpu, uint32_t pc) {
	struct GBA* gba = (struct GBA*) cpu->master;
	return gsHleParticleEnabled && cpu->memory.load32 == GBALoad32 && cpu->memory.store32 == GBAStore32 &&
	    cpu->memory.load16 == GBALoad16 && cpu->memory.store16 == GBAStore16 && cpu->memory.load8 == GBALoad8 &&
	    (uint32_t) gba->memory.activeRegion == (pc >> BASE_OFFSET) && gsPlainBranches(cpu);
}

// The active region's instruction timing, after a switch.
static void _nRegionCosts(struct GsNer* s) {
	s->p = 1 + s->cpu->memory.activeSeqCycles16;
	s->branch = 2 + s->cpu->memory.activeNonseqCycles16 + s->cpu->memory.activeSeqCycles16;
	s->ns = s->cpu->memory.activeNonseqCycles16 - s->cpu->memory.activeSeqCycles16;
}

// bx to Thumb code in EWRAM or the ROM, switching the active region there
// and then as ThumbWritePC does: the bx's own 1 + S16 at the old region's
// timing, the refill at the new one's (the prefetch stall then only applies
// while running from ROM). False (nothing done) for anything else.
static bool _nBxThumb(struct GsNer* s, uint32_t target) {
	uint32_t region = target >> BASE_OFFSET;
	if (!(target & 1)) {
		return false;
	}
	if (region != GBA_REGION_EWRAM &&
	    (region < GBA_REGION_ROM0 || region > GBA_REGION_ROM2_EX || (target & (GBA_SIZE_ROM0 - 2)) >= s->mem->romSize)) {
		return false;
	}
	s->cycles += s->p;
	if (region != (uint32_t) s->mem->activeRegion) {
		s->cpu->memory.setActiveRegion(s->cpu, target & ~1u);
		_nRegionCosts(s);
	}
	s->cycles += s->branch;
	s->last = 0;
	return true;
}

// The world map actors' script command at EWRAM 0x020082CC (an overlay):
// copies a halfword from [[0x020082EC] + 282] to the actor's sprite (+80)
// +30, writes [0x020082E8]'s low byte at +38 and returns 1. Its code is
// checked at each call.
static bool _actEwCmdOk(struct GsNer* s) {
#ifdef GS_PERF_LOG
	if (!((gsNatMask >> 22) & 1)) {
		return false;
	}
#endif
	return gsSig16((const uint8_t*) s->mem->wram + 0x82CC, 13) == 0xB73424FCu;
}

/* Every actor's speed goes through two calls of the library's 16.16 multiply
 * (IWRAM 0x03000118, ARM) and one of its square root (0x030001D8, ARM,
 * through the ROM wrapper 0x08004634 and the bx r3 thunk), each a Thumb <->
 * ARM switch the interpreter leaves its loop for. Here they run in place at
 * the interpreter's timing: the Thumb bx's 1 + S16 and the ARM refill
 * (2 + N32 + S32 of IWRAM), the ARM instructions at IWRAM's timing (as
 * gs_mixout.c's natives for them), and the return bx's 1 + S32 and Thumb
 * refill. A call only runs when its return bx starts before the next event
 * (else the interpreter takes it all). The code is checked once per run. */
static bool _actIwOk(struct GsNer* s) {
#ifdef GS_PERF_LOG
	if (!((gsNatMask >> 23) & 1)) {
		return false;
	}
#endif
	const uint8_t* iwram = (const uint8_t*) s->mem->iwram;
	return s->mem->romSize >= 0x4648 && gsSig32(iwram + 0x118, 5) == 0x368B314Du &&
	    gsSig32(iwram + 0x1D8, 15) == 0xFC2B4523u && gsSig16((const uint8_t*) s->mem->rom + 0x4634, 10) == 0x025E80CFu;
}

// The multiplier's wait on rs (gs_native.h gsnMulWait).
static inline int32_t _nMulWait(uint32_t rs) {
	if ((rs & 0xFFFFFF00) == 0xFFFFFF00 || !(rs & 0xFFFFFF00)) {
		return 1;
	} else if ((rs & 0xFFFF0000) == 0xFFFF0000 || !(rs & 0xFFFF0000)) {
		return 2;
	} else if ((rs & 0xFF000000) == 0xFF000000 || !(rs & 0xFF000000)) {
		return 3;
	}
	return 4;
}

// bx r7 to the multiply: smull r2, r0, r1, r0; lsl r0, r0, #16;
// orr r0, r0, r2, lsr #16; add ip, ip, #1; bx ip (back to Thumb ROM code).
static bool _nMul16Call(struct GsNer* s, int32_t nextEvent) {
	uint32_t* r = s->r;
	const struct GBAMemory* m = s->mem;
	int32_t p = 1 + m->waitstatesSeq32[GBA_REGION_IWRAM];
	int32_t ns = m->waitstatesNonseq32[GBA_REGION_IWRAM] - m->waitstatesSeq32[GBA_REGION_IWRAM];
	int32_t c = s->cycles + s->p + 2 + m->waitstatesNonseq32[GBA_REGION_IWRAM] + m->waitstatesSeq32[GBA_REGION_IWRAM];
	c += p + 1 + _nMulWait(r[0]) + ns;
	c += 3 * p;
	if (c >= nextEvent) {
		return false;
	}
	int64_t d = (int64_t) (int32_t) r[1] * (int64_t) (int32_t) r[0];
	r[2] = (uint32_t) d;
	r[0] = (uint32_t) (d >> 32);
	r[0] = (r[0] << 16) | (r[2] >> 16);
	r[12] += 1;
	s->cycles = c + p + s->branch;
	s->last = 0;
	return true;
}

// The thunk's bx r3 to the square root: movs r1, r0; mov r0, #0; bxmi lr;
// mov r2, #0x8000; 8 rounds (gs_mixout.c _isqrtRound); bx lr.
static bool _nIsqrtCall(struct GsNer* s, int32_t nextEvent) {
	const struct GBAMemory* m = s->mem;
	int32_t p = 1 + m->waitstatesSeq32[GBA_REGION_IWRAM];
	int32_t ns = m->waitstatesNonseq32[GBA_REGION_IWRAM] - m->waitstatesSeq32[GBA_REGION_IWRAM];
	int32_t branch = 2 + m->waitstatesNonseq32[GBA_REGION_IWRAM] + m->waitstatesSeq32[GBA_REGION_IWRAM];
	uint32_t r0 = s->r[0];
	uint32_t r1 = r0;
	uint32_t r2 = s->r[2];
	uint32_t r3 = s->r[3];
	bool n = r1 >> 31;
	bool z = !r1;
	bool c = s->c;
	bool v = s->v;
	int32_t cyc = s->cycles + s->p + branch + 2 * p;
	r0 = 0;
	if (!n) {
		cyc += 2 * p;
		r2 = 0x8000;
		do {
			uint32_t d;
			r0 += r2;
			r3 = r0 * r0;
			cyc += p + _nMulWait(r0) + ns;
			d = r3 - r1;
			n = d >> 31;
			z = !d;
			c = r3 >= r1;
			v = ((r3 ^ r1) & (r3 ^ d)) >> 31;
			if (c && !z) {
				r0 -= r2;
			}
			r0 += r2 >> 1;
			r3 = r0 * r0;
			cyc += p + _nMulWait(r0) + ns;
			d = r3 - r1;
			n = d >> 31;
			z = !d;
			c = r3 >= r1;
			v = ((r3 ^ r1) & (r3 ^ d)) >> 31;
			if (c && !z) {
				r0 -= r2 >> 1;
			}
			c = (r2 >> 1) & 1;
			r2 >>= 2;
			n = false;
			z = !r2;
			cyc += 7 * p + p + (z ? 0 : branch);
		} while (!z);
	}
	if (cyc >= nextEvent) {
		return false;
	}
	s->r[0] = r0;
	s->r[1] = r1;
	s->r[2] = r2;
	s->r[3] = r3;
	s->n = n;
	s->z = z;
	s->c = c;
	s->v = v;
	s->cycles = cyc + p + s->branch;
	s->last = 0;
	return true;
}

#ifdef GS_PERF_LOG
// The update one instruction per call (the first version, kept for the A/B
// against the threaded one below: natmask / actab gate 21 off).
static bool _actStep(struct GsNer* s) {
	uint32_t* r = s->r;
	uint32_t pc = s->pc;
	uint32_t next = pc + WORD_SIZE_THUMB;
	uint32_t v;
	uint32_t sp = r[ARM_SP];
	s->fail = false;
	s->undo = 0;
	s->taken = false;
#define GS_ACT_TAKEN(TARGET) \
	do { \
		next = (TARGET); \
		s->taken = true; \
		s->jump = next; \
	} while (0)
#define GS_ACT_BRANCH(COND, TARGET) \
	if (_nBranch(s, (COND))) { \
		GS_ACT_TAKEN(TARGET); \
	}
#define GS_ACT_LOAD(REG, LOAD) \
	v = (LOAD); \
	if (s->fail) { \
		return false; \
	} \
	r[REG] = v
#define GS_ACT_STORE(ADDRESS, VALUE) \
	_nStore32(s, (ADDRESS), (VALUE), pc); \
	if (s->fail) { \
		return false; \
	}
#define GS_ACT_STORE16(ADDRESS, VALUE) \
	_nStore16(s, (ADDRESS), (VALUE), pc); \
	if (s->fail) { \
		return false; \
	}
	switch (pc) {
	case 0x0800C2F0: r[3] = _nNz(s, 0); break;
	case 0x0800C2F2: GS_ACT_STORE(sp + 12, r[3]); break;
	case 0x0800C2F4: GS_ACT_LOAD(2, _nLoad32(s, r[6], pc)); break;
	case 0x0800C2F6: _nSub(s, r[2], 0); break;
	case 0x0800C2F8: GS_ACT_BRANCH(!s->z, 0x0800C2FC); break;
	case 0x0800C2FA: GS_ACT_BRANCH(true, 0x0800C8FE); break;
	case 0x0800C2FC: GS_ACT_LOAD(3, _nLoad32(s, r[6] + 108, pc)); break;
	case 0x0800C2FE: _nSub(s, r[3], 0); break;
	case 0x0800C300: GS_ACT_BRANCH(s->z, 0x0800C30A); break;
	case 0x0800C302: r[0] = _nAdd(s, r[6], 0); break;
	case 0x0800C304: case 0x0800C34A: {
		uint16_t op;
		LOAD_16(op, pc & (GBA_SIZE_ROM0 - 2), s->mem->rom);
		r[ARM_LR] = pc + 4 + ((int32_t) ((uint32_t) (op & 0x7FF) << 21) >> 9);
		_nAlu(s);
		break;
	}
	case 0x0800C306: case 0x0800C34C: {
		uint16_t op;
		LOAD_16(op, pc & (GBA_SIZE_ROM0 - 2), s->mem->rom);
		uint32_t target = r[ARM_LR] + ((op & 0x7FF) << 1);
		r[ARM_LR] = pc + 3;
		GS_ACT_BRANCH(true, target);
		break;
	}
	case 0x0800C308: GS_ACT_LOAD(2, _nLoad32(s, r[6], pc)); break;
	case 0x0800C30A: _nSub(s, r[2], 0); break;
	case 0x0800C30C: GS_ACT_BRANCH(!s->z, 0x0800C310); break;
	case 0x0800C30E: GS_ACT_BRANCH(true, 0x0800C8FE); break;
	case 0x0800C310: GS_ACT_LOAD(4, _nLoad32(s, sp + 4, pc)); break;
	case 0x0800C312: GS_ACT_LOAD(3, _nLoad8(s, r[4] + 6, pc)); break;
	case 0x0800C314: _nSub(s, r[3], 0); break;
	case 0x0800C316: GS_ACT_BRANCH(s->z, 0x0800C31A); break;
	case 0x0800C318: GS_ACT_BRANCH(true, 0x0800C8FE); break;
	case 0x0800C31A: GS_ACT_LOAD(0, _nLoad32(s, sp, pc)); break;
	case 0x0800C31C: r[4] = _nNz(s, 8); break;
	case 0x0800C31E: GS_ACT_LOAD(3, _nLoad16s(s, r[0] + r[4], pc)); break;
	case 0x0800C320: GS_ACT_LOAD(1, _nLoad16(s, r[0] + 8, pc)); break;
	case 0x0800C322: _nSub(s, r[3], 0); break;
	case 0x0800C324: GS_ACT_BRANCH(s->z, 0x0800C32C); break;
	case 0x0800C326: r[3] = _nSub(s, r[1], 1); break;
	case 0x0800C328: GS_ACT_STORE16(r[0] + 8, r[3]); break;
	case 0x0800C32A: GS_ACT_BRANCH(true, 0x0800C35A); break;
	case 0x0800C32C: GS_ACT_LOAD(5, _nRom32(s, 0x0800C584)); break;
	case 0x0800C32E: GS_ACT_BRANCH(true, 0x0800C336); break;
	case 0x0800C330: r[3] = _nAdd(s, r[1], 1); break;
	case 0x0800C332: GS_ACT_STORE16(r[6] + 4, r[3]); break;
	case 0x0800C334: GS_ACT_LOAD(2, _nLoad32(s, r[6], pc)); break;
	case 0x0800C336: r[4] = _nNz(s, 4); break;
	case 0x0800C338: GS_ACT_LOAD(3, _nLoad16s(s, r[6] + r[4], pc)); break;
	case 0x0800C33A: r[3] = _nLsl(s, r[3], 2); break;
	case 0x0800C33C: GS_ACT_LOAD(3, _nLoadAny32(s, r[2] + r[3], pc)); break;
	case 0x0800C33E: GS_ACT_LOAD(1, _nLoad16(s, r[6] + 4, pc)); break;
	case 0x0800C340: _nSub(s, r[3], 63); break;
	case 0x0800C342: GS_ACT_BRANCH(s->c && !s->z, 0x0800C330); break;
	case 0x0800C344: r[3] = _nLsl(s, r[3], 2); break;
	case 0x0800C346: GS_ACT_LOAD(3, _nLoadAny32(s, r[5] + r[3], pc)); break;
	case 0x0800C348: r[0] = _nAdd(s, r[6], 0); break;
	case 0x0800C34E: _nSub(s, r[0], 0); break;
	case 0x0800C350: GS_ACT_BRANCH(!s->z, 0x0800C334); break;
	case 0x0800C352: GS_ACT_LOAD(3, _nLoad32(s, r[6], pc)); break;
	case 0x0800C354: _nSub(s, r[3], 0); break;
	case 0x0800C356: GS_ACT_BRANCH(!s->z, 0x0800C35A); break;
	case 0x0800C358: GS_ACT_BRANCH(true, 0x0800C8FE); break;
	case 0x0800C35A: GS_ACT_LOAD(0, _nLoad32(s, r[6] + 8, pc)); break;
	case 0x0800C35C: GS_ACT_STORE(sp + 28, r[0]); break;
	case 0x0800C35E: GS_ACT_LOAD(1, _nLoad32(s, r[6] + 12, pc)); break;
	case 0x0800C360: GS_ACT_STORE(sp + 24, r[1]); break;
	case 0x0800C362: GS_ACT_LOAD(2, _nLoad32(s, r[6] + 16, pc)); break;
	case 0x0800C364: GS_ACT_LOAD(4, _nLoad32(s, sp + 4, pc)); break;
	case 0x0800C366: GS_ACT_STORE(sp + 20, r[2]); break;
	case 0x0800C368: GS_ACT_LOAD(3, _nLoad8(s, r[4] + 12, pc)); break;
	case 0x0800C36A: _nSub(s, r[3], 0); break;
	case 0x0800C36C: GS_ACT_BRANCH(s->z, 0x0800C370); break;
	case 0x0800C36E: GS_ACT_BRANCH(true, 0x0800C7D6); break;
	case 0x0800C370: GS_ACT_STORE(sp + 8, r[4]); break;
	case 0x0800C372: GS_ACT_LOAD(3, _nLoad8(s, r[4], pc)); break;
	case 0x0800C374: _nSub(s, r[3], 0); break;
	case 0x0800C376: GS_ACT_BRANCH(s->z, 0x0800C37A); break;
	case 0x0800C378: GS_ACT_BRANCH(true, 0x0800C4F8); break;
	case 0x0800C4F8: r[1] = _nNz(s, 128); break;
	case 0x0800C4FA: GS_ACT_LOAD(3, _nLoad32(s, r[6] + 56, pc)); break;
	case 0x0800C4FC: r[1] = _nLsl(s, r[1], 24); break;
	case 0x0800C4FE: _nSub(s, r[3], r[1]); break;
	case 0x0800C500: GS_ACT_BRANCH(!s->z, 0x0800C504); break;
	case 0x0800C502: GS_ACT_BRANCH(true, 0x0800C60E); break;
	case 0x0800C60E: GS_ACT_LOAD(3, _nLoad32(s, r[6] + 36, pc)); break;
	case 0x0800C610: GS_ACT_LOAD(4, _nLoad32(s, r[6] + 44, pc)); break;
	case 0x0800C612: r[8] = r[3]; _nAlu(s); break;
	case 0x0800C614: r[9] = r[4]; _nAlu(s); break;
	case 0x0800C616: GS_ACT_LOAD(7, _nRom32(s, 0x0800C854)); break;
	case 0x0800C618: r[0] = r[8]; _nAlu(s); break;
	case 0x0800C61A: r[1] = r[8]; _nAlu(s); break;
	case 0x0800C61C: r[12] = pc + 4; _nAlu(s); break;
	case 0x0800C634: _nSub(s, r[0], 0); break;
	case 0x0800C636: GS_ACT_BRANCH(s->z, 0x0800C662); break;
	case 0x0800C662: GS_ACT_STORE(r[6] + 36, r[0]); break;
	case 0x0800C664: GS_ACT_STORE(r[6] + 44, r[0]); break;
	case 0x0800C666: GS_ACT_LOAD(0, _nLoad32(s, sp + 8, pc)); break;
	case 0x0800C668: GS_ACT_LOAD(2, _nLoad8(s, r[0], pc)); break;
	case 0x0800C66A: r[3] = _nNz(s, 1); break;
	case 0x0800C66C: r[3] = _nNz(s, r[3] & r[2]); break;
	case 0x0800C66E: _nSub(s, r[3], 0); break;
	case 0x0800C670: GS_ACT_BRANCH(!s->z, 0x0800C674); break;
	case 0x0800C672: GS_ACT_BRANCH(true, 0x0800C742); break;
	case 0x0800C742: GS_ACT_LOAD(3, _nLoad32(s, sp + 8, pc)); break;
	case 0x0800C744: GS_ACT_LOAD(2, _nLoad8(s, r[3], pc)); break;
	case 0x0800C746: r[3] = _nNz(s, 2); break;
	case 0x0800C748: r[3] = _nNz(s, r[3] & r[2]); break;
	case 0x0800C74A: _nSub(s, r[3], 0); break;
	case 0x0800C74C: GS_ACT_BRANCH(s->z, 0x0800C78A); break;
	case 0x0800C74E: GS_ACT_LOAD(4, _nLoad32(s, r[6] + 20, pc)); break;
	case 0x0800C750: GS_ACT_LOAD(0, _nLoad32(s, sp + 24, pc)); break;
	case 0x0800C752: GS_ACT_STORE(sp + 16, r[4]); break;
	case 0x0800C754: _nSub(s, r[0], r[4]); break;
	case 0x0800C756: GS_ACT_BRANCH(_nLe(s), 0x0800C760); break;
	case 0x0800C760: GS_ACT_LOAD(0, _nLoad32(s, r[6] + 40, pc)); break;
	case 0x0800C762: _nSub(s, r[0], 0); break;
	case 0x0800C764: GS_ACT_BRANCH(_nGe(s), 0x0800C78A); break;
	case 0x0800C78A: GS_ACT_LOAD(3, _nLoad32(s, sp + 8, pc)); break;
	case 0x0800C78C: GS_ACT_LOAD(2, _nLoad8(s, r[3], pc)); break;
	case 0x0800C78E: r[3] = _nNz(s, 4); break;
	case 0x0800C790: r[3] = _nNz(s, r[3] & r[2]); break;
	case 0x0800C792: _nSub(s, r[3], 0); break;
	case 0x0800C794: GS_ACT_BRANCH(s->z, 0x0800C7D6); break;
	case 0x0800C7D6: GS_ACT_LOAD(3, _nLoad32(s, r[6] + 36, pc)); break;
	case 0x0800C7D8: GS_ACT_LOAD(4, _nLoad32(s, sp + 28, pc)); break;
	case 0x0800C7DA: r[4] = _nAdd(s, r[4], r[3]); break;
	case 0x0800C7DC: GS_ACT_STORE(sp + 28, r[4]); break;
	case 0x0800C7DE: GS_ACT_LOAD(0, _nLoad32(s, sp + 24, pc)); break;
	case 0x0800C7E0: GS_ACT_LOAD(3, _nLoad32(s, r[6] + 40, pc)); break;
	case 0x0800C7E2: r[0] = _nAdd(s, r[0], r[3]); break;
	case 0x0800C7E4: GS_ACT_STORE(sp + 24, r[0]); break;
	case 0x0800C7E6: GS_ACT_LOAD(1, _nLoad32(s, sp + 20, pc)); break;
	case 0x0800C7E8: GS_ACT_LOAD(3, _nLoad32(s, r[6] + 44, pc)); break;
	case 0x0800C7EA: r[1] = _nAdd(s, r[1], r[3]); break;
	case 0x0800C7EC: GS_ACT_STORE(sp + 20, r[1]); break;
	case 0x0800C7EE: GS_ACT_LOAD(3, _nLoad32(s, sp + 4, pc)); break;
	case 0x0800C7F0: GS_ACT_LOAD(2, _nLoad8(s, r[3] + 4, pc)); break;
	case 0x0800C7F2: r[3] = _nNz(s, 128); break;
	case 0x0800C7F4: r[3] = _nNz(s, r[3] & r[2]); break;
	case 0x0800C7F6: _nSub(s, r[3], 0); break;
	case 0x0800C7F8: GS_ACT_BRANCH(s->z, 0x0800C81C); break;
	case 0x0800C81C: GS_ACT_LOAD(1, _nLoad32(s, sp, pc)); break;
	case 0x0800C81E: GS_ACT_LOAD(3, _nLoad8(s, r[1], pc)); break;
	case 0x0800C820: _nSub(s, r[3], 17); break;
	case 0x0800C822: GS_ACT_BRANCH(s->z, 0x0800C842); break;
	case 0x0800C824: _nSub(s, r[3], 17); break;
	case 0x0800C826: GS_ACT_BRANCH(_nGt(s), 0x0800C82E); break;
	case 0x0800C828: _nSub(s, r[3], 16); break;
	case 0x0800C82A: GS_ACT_BRANCH(s->z, 0x0800C834); break;
	case 0x0800C82C: GS_ACT_BRANCH(true, 0x0800C87A); break;
	case 0x0800C87A: GS_ACT_LOAD(2, _nLoad32(s, sp + 12, pc)); break;
	case 0x0800C87C: _nSub(s, r[2], 0); break;
	case 0x0800C87E: GS_ACT_BRANCH(s->z, 0x0800C8B0); break;
	case 0x0800C8B0: GS_ACT_LOAD(0, _nLoad32(s, sp + 28, pc)); break;
	case 0x0800C8B2: GS_ACT_STORE(r[6] + 8, r[0]); break;
	case 0x0800C8B4: GS_ACT_LOAD(1, _nLoad32(s, sp + 24, pc)); break;
	case 0x0800C8B6: GS_ACT_STORE(r[6] + 12, r[1]); break;
	case 0x0800C8B8: GS_ACT_LOAD(2, _nLoad32(s, sp + 20, pc)); break;
	case 0x0800C8BA: GS_ACT_STORE(r[6] + 16, r[2]); break;
	case 0x0800C8BC: GS_ACT_LOAD(3, _nLoad32(s, sp + 4, pc)); break;
	case 0x0800C8BE: GS_ACT_LOAD(2, _nLoad8(s, r[3] + 5, pc)); break;
	case 0x0800C8C0: r[3] = _nNz(s, 1); break;
	case 0x0800C8C2: r[3] = _nNz(s, r[3] & r[2]); break;
	case 0x0800C8C4: _nSub(s, r[3], 0); break;
	case 0x0800C8C6: GS_ACT_BRANCH(s->z, 0x0800C8FE); break;
	case 0x0800C8C8: GS_ACT_LOAD(4, _nLoad32(s, r[6] + 36, pc)); break;
	case 0x0800C8CA: GS_ACT_STORE(sp + 28, r[4]); break;
	case 0x0800C8CC: GS_ACT_LOAD(0, _nLoad32(s, r[6] + 44, pc)); break;
	case 0x0800C8CE: GS_ACT_STORE(sp + 20, r[0]); break;
	case 0x0800C8D0: _nSub(s, r[4], 0); break;
	case 0x0800C8D2: GS_ACT_BRANCH(!s->z, 0x0800C8D8); break;
	case 0x0800C8D4: _nSub(s, r[0], 0); break;
	case 0x0800C8D6: GS_ACT_BRANCH(s->z, 0x0800C8FE); break;
	case 0x0800C8FE: GS_ACT_LOAD(1, _nLoad32(s, sp + 32, pc)); break;
	case 0x0800C900: GS_ACT_LOAD(2, _nLoad32(s, sp + 4, pc)); break;
	case 0x0800C902: GS_ACT_LOAD(3, _nLoad32(s, sp, pc)); break;
	case 0x0800C904: r[1] = _nSub(s, r[1], 1); break;
	case 0x0800C906: r[2] = _nAdd(s, r[2], 112); break;
	case 0x0800C908: r[3] = _nAdd(s, r[3], 112); break;
	case 0x0800C90A: GS_ACT_STORE(sp + 32, r[1]); break;
	case 0x0800C90C: GS_ACT_STORE(sp + 4, r[2]); break;
	case 0x0800C90E: GS_ACT_STORE(sp, r[3]); break;
	case 0x0800C910: r[6] = _nAdd(s, r[6], 112); break;
	case 0x0800C912: _nSub(s, r[1], 0); break;
	case 0x0800C914: GS_ACT_BRANCH(!_nGe(s), 0x0800C918); break;
	case 0x0800C916: GS_ACT_BRANCH(true, 0x0800C2F0); break;
	case 0x08007350:
		if (!(r[3] & 1) || (r[3] >> BASE_OFFSET) != (pc >> BASE_OFFSET)) {
			return false;
		}
		GS_ACT_BRANCH(true, r[3] & ~1u);
		break;
	case 0x0800CEA4: if (!_nPush(s, (1 << 5) | (1 << 6) | (1 << ARM_LR), pc)) return false; break;
	case 0x0800CEA6: r[5] = _nAdd(s, r[0], 0); break;
	case 0x0800CEA8: r[1] = _nNz(s, 4); break;
	case 0x0800CEAA: GS_ACT_LOAD(6, _nLoad16s(s, r[5] + r[1], pc)); break;
	case 0x0800CEAC: GS_ACT_LOAD(2, _nLoad32(s, r[5], pc)); break;
	case 0x0800CEAE: r[3] = _nLsl(s, r[6], 2); break;
	case 0x0800CEB0: r[3] = _nAdd(s, r[3], r[2]); break;
	case 0x0800CEB2: GS_ACT_LOAD(3, _nLoadAny32(s, r[3] + 4, pc)); break;
	case 0x0800CEB4: {
		uint16_t op;
		LOAD_16(op, pc & (GBA_SIZE_ROM0 - 2), s->mem->rom);
		r[ARM_LR] = pc + 4 + ((int32_t) ((uint32_t) (op & 0x7FF) << 21) >> 9);
		_nAlu(s);
		break;
	}
	case 0x0800CEB6: {
		uint16_t op;
		LOAD_16(op, pc & (GBA_SIZE_ROM0 - 2), s->mem->rom);
		uint32_t target = r[ARM_LR] + ((op & 0x7FF) << 1);
		r[ARM_LR] = pc + 3;
		GS_ACT_BRANCH(true, target);
		break;
	}
	case 0x0800CEB8: _nSub(s, r[0], 0); break;
	case 0x0800CEBA: GS_ACT_BRANCH(s->z, 0x0800CEC0); break;
	case 0x0800CEBC: r[0] = _nNz(s, 0); break;
	case 0x0800CEBE: GS_ACT_BRANCH(true, 0x0800CED0); break;
	case 0x0800CED0: if (!_nPop(s, (1 << 5) | (1 << 6), pc)) return false; break;
	case 0x0800CED2: if (!_nPop(s, 1 << 1, pc)) return false; break;
	case 0x0800CED4:
		if (!(r[1] & 1) || (r[1] >> BASE_OFFSET) != (pc >> BASE_OFFSET)) {
			return false;
		}
		GS_ACT_BRANCH(true, r[1] & ~1u);
		break;
	default:
		return false;
	}
#undef GS_ACT_TAKEN
#undef GS_ACT_BRANCH
#undef GS_ACT_LOAD
#undef GS_ACT_STORE
#undef GS_ACT_STORE16
	s->pc = next;
	return true;
}

static bool _actJumpStepped(struct ARMCore* cpu, uint32_t pc) {
	struct GsNer s;
	_nerStart(cpu, &s);
	unsigned steps = 0;
	while (s.cycles < cpu->nextEvent) {
		s.pc = pc;
		if (!_actStep(&s)) {
			break;
		}
		pc = s.pc;
		++steps;
	}
	if (!steps) {
		return false;
	}
	_nerCommit(cpu, &s, pc);
	++gsActorEntries;
	gsActorSteps += steps;
	return true;
}
#endif

/* Threaded natives: every instruction a label (its case for a dispatch, a
 * goto target otherwise), the interpreter's own event check before each,
 * and straight-line code and known branch targets reached by a direct goto
 * instead of a switch per instruction. The ending macros:
 *   GS_T_NEXT(N)  on to the next instruction N (native);
 *   GS_T_STOP(N)  on to N, the interpreter's;
 *   GS_T_GO(T)    after a taken branch (cycles counted), on to T (native);
 *   GS_T_LEAVE(T) the same, T the interpreter's;
 *   GS_T_DISP(T)  the same, T found at run time (bl, bx).
 * A load / store that can't run here goes to `out` before doing anything,
 * the interpreter taking that instruction. */
#define GS_T(ADDR) \
	case ADDR: \
	L_##ADDR: __attribute__((unused)); \
		pc = (ADDR); \
		if (s.cycles >= nextEvent) { \
			goto out; \
		}
#define GS_T_NEXT(N) \
	s.taken = false; \
	++steps; \
	goto L_##N
#define GS_T_STOP(N) \
	s.taken = false; \
	++steps; \
	pc = (N); \
	goto out
#define GS_T_GO(T) \
	s.taken = true; \
	s.jump = (T); \
	++steps; \
	goto L_##T
#define GS_T_LEAVE(T) \
	s.taken = true; \
	s.jump = (T); \
	++steps; \
	pc = (T); \
	goto out
#define GS_T_DISP(T) \
	pc = (T); \
	s.taken = true; \
	s.jump = pc; \
	++steps; \
	goto dispatch
#define GS_T_B(T) \
	_nBranch(&s, true); \
	GS_T_GO(T)
// Conditional branches: both ways native / taken to the interpreter / the
// fall-through the interpreter's.
#define GS_T_BR(COND, T, N) \
	if (_nBranch(&s, (COND))) { \
		GS_T_GO(T); \
	} \
	GS_T_NEXT(N)
#define GS_T_BRX(COND, T, N) \
	if (_nBranch(&s, (COND))) { \
		GS_T_LEAVE(T); \
	} \
	GS_T_NEXT(N)
#define GS_T_BRS(COND, T, N) \
	if (_nBranch(&s, (COND))) { \
		GS_T_GO(T); \
	} \
	GS_T_STOP(N)
#define GS_T_LOAD(REG, LOAD) \
	v = (LOAD); \
	if (s.fail) { \
		goto out; \
	} \
	r[REG] = v
#define GS_T_STORE(ADDRESS, VALUE) \
	s.undo = 0; \
	_nStore32(&s, (ADDRESS), (VALUE), pc); \
	if (s.fail) { \
		goto out; \
	}
#define GS_T_STORE16(ADDRESS, VALUE) \
	s.undo = 0; \
	_nStore16(&s, (ADDRESS), (VALUE), pc); \
	if (s.fail) { \
		goto out; \
	}
// bl, first half: lr = pc + 4 + (hi << 12); second half: on to lr + (lo << 1),
// lr = the next instruction | 1.
#define GS_T_BL1() \
	{ \
		uint16_t op; \
		LOAD_16(op, pc & (GBA_SIZE_ROM0 - 2), s.mem->rom); \
		r[ARM_LR] = pc + 4 + ((int32_t) ((uint32_t) (op & 0x7FF) << 21) >> 9); \
		_nAlu(&s); \
	}
#define GS_T_BL2() \
	{ \
		uint16_t op; \
		LOAD_16(op, pc & (GBA_SIZE_ROM0 - 2), s.mem->rom); \
		uint32_t target = r[ARM_LR] + ((op & 0x7FF) << 1); \
		r[ARM_LR] = pc + 3; \
		_nBranch(&s, true); \
		GS_T_DISP(target); \
	}

// The generated natives (tools/gen_native.py, specs in tools/gen_specs).
#include "gs_gen/gs_gen_helpers.inc"
#include "gs_gen/actor.inc"
#include "gs_gen/gs2.inc"
// The same, moved to the English ROM (AGFE; tools/gs3d/gen_specs/gs2en.json).
#include "gs_gen/gs2en.inc"
#ifdef GS_GEN_BATTLE
#include "gs_gen/battle.inc"
#include "gs_gen/battle20.inc"
#endif

// La Edad Perdida's hottest interpreted Thumb code (world map field and
// battle, from an Azahar codeprof of slot 3 walking into a battle): the
// generated native, entered at its block starts (arm.c marks them for GS2
// only). Gate 25 (natmask / actab) turns it off for an A/B.
#ifdef GS_PERF_LOG
// Lockstep check of the generated native at one instruction (perf builds):
// sdmc:/3ds/mgba/gencheck.on holds its address in hex. Each entry there runs
// the native, then the interpreter alone from the same state up to the
// native's exit PC and cycle count, and gencheck.log gets the first
// differences (the interpreter's result is kept). Debug only: memory isn't
// rolled back, so a native that stored and went on has its stores repeated.
extern void gsThumbStep1(struct ARMCore* cpu);
struct GsGenSnap {
	struct ARMCore cpu;
	int region;
	uint32_t last, lastJump, biosPrefetch;
	bool haltPending;
	int idleStep;
};
static uint32_t gsGenCheckPc = 1; // 1: gencheck.on not read yet
static unsigned gsGenChecks, gsGenCheckBad;
static struct GsGenSnap gsGenIn, gsGenNat;

static void _genSnap(const struct ARMCore* cpu, struct GsGenSnap* sn) {
	const struct GBA* gba = (const struct GBA*) cpu->master;
	sn->cpu = *cpu;
	sn->region = gba->memory.activeRegion;
	sn->last = gba->memory.lastPrefetchedPc;
	sn->lastJump = gba->lastJump;
	sn->biosPrefetch = gba->memory.biosPrefetch;
	sn->haltPending = gba->haltPending;
	sn->idleStep = gba->idleDetectionStep;
}

static void _genRestore(struct ARMCore* cpu, const struct GsGenSnap* sn) {
	struct GBA* gba = (struct GBA*) cpu->master;
	*cpu = sn->cpu;
	gba->memory.activeRegion = sn->region;
	gba->memory.lastPrefetchedPc = sn->last;
	gba->lastJump = sn->lastJump;
	gba->memory.biosPrefetch = sn->biosPrefetch;
	gba->haltPending = sn->haltPending;
	gba->idleDetectionStep = sn->idleStep;
}

static bool _gs2GenChecked(struct ARMCore* cpu) {
	extern bool gsGs2English;
	_genSnap(cpu, &gsGenIn);
	if (!(gsGs2English ? gsTryGenGs2En(cpu) : gsTryGenGs2(cpu))) {
		return false;
	}
	_genSnap(cpu, &gsGenNat);
	_genRestore(cpu, &gsGenIn);
	int steps = 0;
	do {
		gsThumbStep1(cpu);
		++steps;
	} while (steps < 4096 && cpu->cpsr.t &&
	         cpu->gprs[ARM_PC] != gsGenNat.cpu.gprs[ARM_PC] &&
	         cpu->cycles < gsGenNat.cpu.cycles + 2000);
	struct GsGenSnap it;
	_genSnap(cpu, &it);
	++gsGenChecks;
	char d[512];
	int n = 0;
	int i;
	for (i = 0; i < 16; ++i) {
		if (it.cpu.gprs[i] != gsGenNat.cpu.gprs[i]) {
			n += snprintf(d + n, sizeof(d) - n, " r%d %08X/%08X", i, (unsigned) gsGenNat.cpu.gprs[i], (unsigned) it.cpu.gprs[i]);
		}
	}
#define GS_GC_CMP(NAME, A, B) \
	if ((uint32_t) (A) != (uint32_t) (B) && n < (int) sizeof(d) - 48) { \
		n += snprintf(d + n, sizeof(d) - n, " %s %08X/%08X", NAME, (unsigned) (A), (unsigned) (B)); \
	}
	GS_GC_CMP("cpsr", gsGenNat.cpu.cpsr.packed, it.cpu.cpsr.packed)
	GS_GC_CMP("cyc", gsGenNat.cpu.cycles - gsGenIn.cpu.cycles, it.cpu.cycles - gsGenIn.cpu.cycles)
	GS_GC_CMP("pf0", gsGenNat.cpu.prefetch[0], it.cpu.prefetch[0])
	GS_GC_CMP("pf1", gsGenNat.cpu.prefetch[1], it.cpu.prefetch[1])
	GS_GC_CMP("region", gsGenNat.region, it.region)
	GS_GC_CMP("lastPf", gsGenNat.last, it.last)
	GS_GC_CMP("lastJump", gsGenNat.lastJump, it.lastJump)
	GS_GC_CMP("halt", gsGenNat.haltPending, it.haltPending)
	GS_GC_CMP("ne", gsGenNat.cpu.nextEvent, it.cpu.nextEvent)
#undef GS_GC_CMP
	if (n && gsGenCheckBad++ < 40) {
		FILE* f = fopen("sdmc:/3ds/mgba/gencheck.log", "a");
		if (f) {
			fprintf(f, "#%u at %08X in: lr %08X sp %08X lastPf %08X lastJump %08X cyc %d ne %d; steps %d; native/interp:%s\n",
			        gsGenChecks, (unsigned) gsGenCheckPc, (unsigned) gsGenIn.cpu.gprs[ARM_LR], (unsigned) gsGenIn.cpu.gprs[ARM_SP],
			        (unsigned) gsGenIn.last, (unsigned) gsGenIn.lastJump, (int) gsGenIn.cpu.cycles, (int) gsGenIn.cpu.nextEvent, steps, d);
			fclose(f);
		}
	}
	if ((gsGenChecks & 0xFFF) == 0) {
		FILE* f = fopen("sdmc:/3ds/mgba/gencheck.log", "a");
		if (f) {
			fprintf(f, "checks %u differing %u\n", gsGenChecks, gsGenCheckBad);
			fclose(f);
		}
	}
	return true;
}
#endif

__attribute__((noinline)) bool gsTryGs2GenJump(struct ARMCore* cpu) {
	GS_NAT_GATE(25);
#ifdef GS_PERF_LOG
	if (UNLIKELY(gsGenCheckPc == 1)) {
		gsGenCheckPc = 0;
		FILE* f = fopen("sdmc:/3ds/mgba/gencheck.on", "r");
		if (f) {
			unsigned v;
			if (fscanf(f, "%x", &v) == 1) {
				gsGenCheckPc = v;
			}
			fclose(f);
		}
	}
	if (UNLIKELY(gsGenCheckPc) && cpu->gprs[ARM_PC] - WORD_SIZE_THUMB == gsGenCheckPc) {
		return _gs2GenChecked(cpu);
	}
#endif
	// The English ROM's version (arm.c marks its block starts there).
	extern bool gsGs2English;
	if (gsGs2English) {
		return gsTryGenGs2En(cpu);
	}
	return gsTryGenGs2(cpu);
}

// Called (arm.c) at any Thumb PC of the update (ARM_PC 0x0800C2F2-0x0800C918).
__attribute__((noinline)) bool gsTryActorJump(struct ARMCore* cpu) {
	GS_NAT_GATE(19);
#ifdef GS_PERF_LOG
	// Gate 24: the generator's version of this native (the A/B against it).
	if ((gsNatMask >> 24) & 1) {
		return gsTryGenActor(cpu);
	}
#endif
	struct GBA* gba = (struct GBA*) cpu->master;
	uint32_t pc = cpu->gprs[ARM_PC] - WORD_SIZE_THUMB;
	if (!_nerUsable(cpu, pc) || !_actCodeOk(gba)) {
		return false;
	}
#ifdef GS_PERF_LOG
	if (!((gsNatMask >> 21) & 1)) {
		return _actJumpStepped(cpu, pc);
	}
#endif
	struct GsNer s;
	_nerStart(cpu, &s);
	uint32_t* r = s.r;
	const int32_t nextEvent = cpu->nextEvent;
	unsigned steps = 0;
	uint32_t v;
	int iw = -1; // _actIwOk, once
	// The inline IWRAM mul16/isqrt calls were exact but measured 0.17 ms per
	// frame slower on the Old 3DS world map (icache, 2026-11-23): off, so
	// the native stops at the first bx r7 and the interpreter does the rest.
#define GS_ACT_IWRAM_CALLS 0
#define GS_ACT_IW() (GS_ACT_IWRAM_CALLS && (iw >= 0 ? iw : (iw = _actIwOk(&s))))
dispatch:
	switch (pc) {
	default:
		goto out;
	// Slot head (walk B).
	GS_T(0x0800C2F0) r[3] = _nNz(&s, 0); GS_T_NEXT(0x0800C2F2); // movs r3, #0
	GS_T(0x0800C2F2) GS_T_STORE(r[13] + 12, r[3]); GS_T_NEXT(0x0800C2F4); // str r3, [sp, #12]
	GS_T(0x0800C2F4) GS_T_LOAD(2, _nLoad32(&s, r[6], pc)); GS_T_NEXT(0x0800C2F6); // ldr r2, [r6, #0]
	GS_T(0x0800C2F6) _nSub(&s, r[2], 0); GS_T_NEXT(0x0800C2F8); // cmp r2, #0
	GS_T(0x0800C2F8) GS_T_BR(!s.z, 0x0800C2FC, 0x0800C2FA); // bne
	GS_T(0x0800C2FA) GS_T_B(0x0800C8FE); // b next
	GS_T(0x0800C2FC) GS_T_LOAD(3, _nLoad32(&s, r[6] + 108, pc)); GS_T_NEXT(0x0800C2FE); // ldr r3, [r6, #108]
	GS_T(0x0800C2FE) _nSub(&s, r[3], 0); GS_T_NEXT(0x0800C300); // cmp r3, #0
	GS_T(0x0800C300) GS_T_BR(s.z, 0x0800C30A, 0x0800C302); // beq
	GS_T(0x0800C302) r[0] = _nAdd(&s, r[6], 0); GS_T_NEXT(0x0800C304); // adds r0, r6, #0
	GS_T(0x0800C304) GS_T_BL1(); GS_T_NEXT(0x0800C306); // bl (the interpreter's callee)
	GS_T(0x0800C306) GS_T_BL2();
	GS_T(0x0800C308) GS_T_LOAD(2, _nLoad32(&s, r[6], pc)); GS_T_NEXT(0x0800C30A); // ldr r2, [r6, #0]
	GS_T(0x0800C30A) _nSub(&s, r[2], 0); GS_T_NEXT(0x0800C30C); // cmp r2, #0
	GS_T(0x0800C30C) GS_T_BR(!s.z, 0x0800C310, 0x0800C30E); // bne
	GS_T(0x0800C30E) GS_T_B(0x0800C8FE); // b next
	GS_T(0x0800C310) GS_T_LOAD(4, _nLoad32(&s, r[13] + 4, pc)); GS_T_NEXT(0x0800C312); // ldr r4, [sp, #4]
	GS_T(0x0800C312) GS_T_LOAD(3, _nLoad8(&s, r[4] + 6, pc)); GS_T_NEXT(0x0800C314); // ldrb r3, [r4, #6]
	GS_T(0x0800C314) _nSub(&s, r[3], 0); GS_T_NEXT(0x0800C316); // cmp r3, #0
	GS_T(0x0800C316) GS_T_BR(s.z, 0x0800C31A, 0x0800C318); // beq
	GS_T(0x0800C318) GS_T_B(0x0800C8FE); // b next
	GS_T(0x0800C31A) GS_T_LOAD(0, _nLoad32(&s, r[13], pc)); GS_T_NEXT(0x0800C31C); // ldr r0, [sp, #0]
	GS_T(0x0800C31C) r[4] = _nNz(&s, 8); GS_T_NEXT(0x0800C31E); // movs r4, #8
	GS_T(0x0800C31E) GS_T_LOAD(3, _nLoad16s(&s, r[0] + r[4], pc)); GS_T_NEXT(0x0800C320); // ldrsh r3, [r0, r4]
	GS_T(0x0800C320) GS_T_LOAD(1, _nLoad16(&s, r[0] + 8, pc)); GS_T_NEXT(0x0800C322); // ldrh r1, [r0, #8]
	GS_T(0x0800C322) _nSub(&s, r[3], 0); GS_T_NEXT(0x0800C324); // cmp r3, #0
	GS_T(0x0800C324) GS_T_BR(s.z, 0x0800C32C, 0x0800C326); // beq
	GS_T(0x0800C326) r[3] = _nSub(&s, r[1], 1); GS_T_NEXT(0x0800C328); // subs r3, r1, #1
	GS_T(0x0800C328) GS_T_STORE16(r[0] + 8, r[3]); GS_T_NEXT(0x0800C32A); // strh r3, [r0, #8]
	GS_T(0x0800C32A) GS_T_B(0x0800C35A); // b
	GS_T(0x0800C32C) GS_T_LOAD(5, _nRom32(&s, 0x0800C584)); GS_T_NEXT(0x0800C32E); // ldr r5, =commands
	GS_T(0x0800C32E) GS_T_B(0x0800C336); // b
	// Script commands: values above 63 just advance the script.
	GS_T(0x0800C330) r[3] = _nAdd(&s, r[1], 1); GS_T_NEXT(0x0800C332); // adds r3, r1, #1
	GS_T(0x0800C332) GS_T_STORE16(r[6] + 4, r[3]); GS_T_NEXT(0x0800C334); // strh r3, [r6, #4]
	GS_T(0x0800C334) GS_T_LOAD(2, _nLoad32(&s, r[6], pc)); GS_T_NEXT(0x0800C336); // ldr r2, [r6, #0]
	GS_T(0x0800C336) r[4] = _nNz(&s, 4); GS_T_NEXT(0x0800C338); // movs r4, #4
	GS_T(0x0800C338) GS_T_LOAD(3, _nLoad16s(&s, r[6] + r[4], pc)); GS_T_NEXT(0x0800C33A); // ldrsh r3, [r6, r4]
	GS_T(0x0800C33A) r[3] = _nLsl(&s, r[3], 2); GS_T_NEXT(0x0800C33C); // lsls r3, r3, #2
	GS_T(0x0800C33C) GS_T_LOAD(3, _nLoadAny32(&s, r[2] + r[3], pc)); GS_T_NEXT(0x0800C33E); // ldr r3, [r2, r3]
	GS_T(0x0800C33E) GS_T_LOAD(1, _nLoad16(&s, r[6] + 4, pc)); GS_T_NEXT(0x0800C340); // ldrh r1, [r6, #4]
	GS_T(0x0800C340) _nSub(&s, r[3], 63); GS_T_NEXT(0x0800C342); // cmp r3, #63
	GS_T(0x0800C342) GS_T_BR(s.c && !s.z, 0x0800C330, 0x0800C344); // bhi
	GS_T(0x0800C344) r[3] = _nLsl(&s, r[3], 2); GS_T_NEXT(0x0800C346); // lsls r3, r3, #2
	GS_T(0x0800C346) GS_T_LOAD(3, _nLoadAny32(&s, r[5] + r[3], pc)); GS_T_NEXT(0x0800C348); // ldr r3, [r5, r3]
	GS_T(0x0800C348) r[0] = _nAdd(&s, r[6], 0); GS_T_NEXT(0x0800C34A); // adds r0, r6, #0
	GS_T(0x0800C34A) GS_T_BL1(); GS_T_NEXT(0x0800C34C); // bl 0x08007350 (the command)
	GS_T(0x0800C34C) GS_T_BL2();
	GS_T(0x0800C34E) _nSub(&s, r[0], 0); GS_T_NEXT(0x0800C350); // cmp r0, #0
	GS_T(0x0800C350) GS_T_BR(!s.z, 0x0800C334, 0x0800C352); // bne: next command
	GS_T(0x0800C352) GS_T_LOAD(3, _nLoad32(&s, r[6], pc)); GS_T_NEXT(0x0800C354); // ldr r3, [r6, #0]
	GS_T(0x0800C354) _nSub(&s, r[3], 0); GS_T_NEXT(0x0800C356); // cmp r3, #0
	GS_T(0x0800C356) GS_T_BR(!s.z, 0x0800C35A, 0x0800C358); // bne
	GS_T(0x0800C358) GS_T_B(0x0800C8FE); // b next
	GS_T(0x0800C35A) GS_T_LOAD(0, _nLoad32(&s, r[6] + 8, pc)); GS_T_NEXT(0x0800C35C); // ldr r0, [r6, #8]
	GS_T(0x0800C35C) GS_T_STORE(r[13] + 28, r[0]); GS_T_NEXT(0x0800C35E); // str r0, [sp, #28]
	GS_T(0x0800C35E) GS_T_LOAD(1, _nLoad32(&s, r[6] + 12, pc)); GS_T_NEXT(0x0800C360); // ldr r1, [r6, #12]
	GS_T(0x0800C360) GS_T_STORE(r[13] + 24, r[1]); GS_T_NEXT(0x0800C362); // str r1, [sp, #24]
	GS_T(0x0800C362) GS_T_LOAD(2, _nLoad32(&s, r[6] + 16, pc)); GS_T_NEXT(0x0800C364); // ldr r2, [r6, #16]
	GS_T(0x0800C364) GS_T_LOAD(4, _nLoad32(&s, r[13] + 4, pc)); GS_T_NEXT(0x0800C366); // ldr r4, [sp, #4]
	GS_T(0x0800C366) GS_T_STORE(r[13] + 20, r[2]); GS_T_NEXT(0x0800C368); // str r2, [sp, #20]
	GS_T(0x0800C368) GS_T_LOAD(3, _nLoad8(&s, r[4] + 12, pc)); GS_T_NEXT(0x0800C36A); // ldrb r3, [r4, #12]
	GS_T(0x0800C36A) _nSub(&s, r[3], 0); GS_T_NEXT(0x0800C36C); // cmp r3, #0
	GS_T(0x0800C36C) GS_T_BR(s.z, 0x0800C370, 0x0800C36E); // beq
	GS_T(0x0800C36E) GS_T_B(0x0800C7D6); // b
	GS_T(0x0800C370) GS_T_STORE(r[13] + 8, r[4]); GS_T_NEXT(0x0800C372); // str r4, [sp, #8]
	GS_T(0x0800C372) GS_T_LOAD(3, _nLoad8(&s, r[4], pc)); GS_T_NEXT(0x0800C374); // ldrb r3, [r4, #0]
	GS_T(0x0800C374) _nSub(&s, r[3], 0); GS_T_NEXT(0x0800C376); // cmp r3, #0
	GS_T(0x0800C376) GS_T_BRX(s.z, 0x0800C37A, 0x0800C378); // beq (interpreter)
	GS_T(0x0800C378) GS_T_B(0x0800C4F8); // b
	GS_T(0x0800C4F8) r[1] = _nNz(&s, 128); GS_T_NEXT(0x0800C4FA); // movs r1, #128
	GS_T(0x0800C4FA) GS_T_LOAD(3, _nLoad32(&s, r[6] + 56, pc)); GS_T_NEXT(0x0800C4FC); // ldr r3, [r6, #56]
	GS_T(0x0800C4FC) r[1] = _nLsl(&s, r[1], 24); GS_T_NEXT(0x0800C4FE); // lsls r1, r1, #24
	GS_T(0x0800C4FE) _nSub(&s, r[3], r[1]); GS_T_NEXT(0x0800C500); // cmp r3, r1
	GS_T(0x0800C500) GS_T_BRX(!s.z, 0x0800C504, 0x0800C502); // bne (interpreter)
	GS_T(0x0800C502) GS_T_B(0x0800C60E); // b
	// Speed: r8 = vx, r9 = vz, up to the first multiply's bx (interpreter).
	GS_T(0x0800C60E) GS_T_LOAD(3, _nLoad32(&s, r[6] + 36, pc)); GS_T_NEXT(0x0800C610); // ldr r3, [r6, #36]
	GS_T(0x0800C610) GS_T_LOAD(4, _nLoad32(&s, r[6] + 44, pc)); GS_T_NEXT(0x0800C612); // ldr r4, [r6, #44]
	GS_T(0x0800C612) r[8] = r[3]; _nAlu(&s); GS_T_NEXT(0x0800C614); // mov r8, r3
	GS_T(0x0800C614) r[9] = r[4]; _nAlu(&s); GS_T_NEXT(0x0800C616); // mov r9, r4
	GS_T(0x0800C616) GS_T_LOAD(7, _nRom32(&s, 0x0800C854)); GS_T_NEXT(0x0800C618); // ldr r7, =mul16
	GS_T(0x0800C618) r[0] = r[8]; _nAlu(&s); GS_T_NEXT(0x0800C61A); // mov r0, r8
	GS_T(0x0800C61A) r[1] = r[8]; _nAlu(&s); GS_T_NEXT(0x0800C61C); // mov r1, r8
	GS_T(0x0800C61C) r[12] = pc + 4; _nAlu(&s); GS_T_NEXT(0x0800C61E); // mov ip, pc
	GS_T(0x0800C61E) // bx r7: vx * vx
		if (r[7] != 0x03000118u || r[12] != 0x0800C620u || !GS_ACT_IW() || !_nMul16Call(&s, nextEvent)) {
			goto out;
		}
		GS_T_GO(0x0800C620);
	GS_T(0x0800C620) r[3] = _nAdd(&s, r[0], 0); GS_T_NEXT(0x0800C622); // adds r3, r0, #0
	GS_T(0x0800C622) r[1] = r[9]; _nAlu(&s); GS_T_NEXT(0x0800C624); // mov r1, r9
	GS_T(0x0800C624) r[0] = r[9]; _nAlu(&s); GS_T_NEXT(0x0800C626); // mov r0, r9
	GS_T(0x0800C626) r[0] = _nNz(&s, r[0]); GS_T_NEXT(0x0800C628); // movs r0, r0 (lsls #0: C kept)
	GS_T(0x0800C628) r[12] = pc + 4; _nAlu(&s); GS_T_NEXT(0x0800C62A); // mov ip, pc
	GS_T(0x0800C62A) // bx r7: vz * vz
		if (r[7] != 0x03000118u || r[12] != 0x0800C62Cu || !GS_ACT_IW() || !_nMul16Call(&s, nextEvent)) {
			goto out;
		}
		GS_T_GO(0x0800C62C);
	GS_T(0x0800C62C) r[3] = _nAdd(&s, r[3], r[0]); GS_T_NEXT(0x0800C62E); // adds r3, r3, r0
	GS_T(0x0800C62E) r[0] = _nAdd(&s, r[3], 0); GS_T_NEXT(0x0800C630); // adds r0, r3, #0
	GS_T(0x0800C630) GS_T_BL1(); GS_T_NEXT(0x0800C632); // bl 0x08004634 (square root)
	GS_T(0x0800C632) GS_T_BL2();
	// The square root's ROM wrapper (checked with the IWRAM code).
	GS_T(0x08004634) // push {lr}
		s.undo = 0;
		if (!GS_ACT_IW() || !_nPush(&s, 1 << ARM_LR, pc)) {
			goto out;
		}
		GS_T_NEXT(0x08004636);
	GS_T(0x08004636) GS_T_LOAD(3, _nRom32(&s, 0x08004644u)); GS_T_NEXT(0x08004638); // ldr r3, =0x030001D8
	GS_T(0x08004638) GS_T_BL1(); GS_T_NEXT(0x0800463A); // bl 0x08007350 (bx r3)
	GS_T(0x0800463A) GS_T_BL2();
	GS_T(0x0800463C) r[0] = _nLsl(&s, r[0], 8); GS_T_NEXT(0x0800463E); // lsls r0, r0, #8
	GS_T(0x0800463E) // pop {r1}
		if (!_nPop(&s, 1 << 1, pc)) {
			goto out;
		}
		GS_T_NEXT(0x08004640);
	GS_T(0x08004640) // bx r1 (Thumb, this region)
		if (!(r[1] & 1) || (r[1] >> BASE_OFFSET) != (pc >> BASE_OFFSET)) {
			goto out;
		}
		_nBranch(&s, true);
		GS_T_DISP(r[1] & ~1u);
	// Back from the square root.
	GS_T(0x0800C634) _nSub(&s, r[0], 0); GS_T_NEXT(0x0800C636); // cmp r0, #0
	GS_T(0x0800C636) GS_T_BRS(s.z, 0x0800C662, 0x0800C638); // beq (moving: interpreter)
	GS_T(0x0800C662) GS_T_STORE(r[6] + 36, r[0]); GS_T_NEXT(0x0800C664); // str r0, [r6, #36]
	GS_T(0x0800C664) GS_T_STORE(r[6] + 44, r[0]); GS_T_NEXT(0x0800C666); // str r0, [r6, #44]
	GS_T(0x0800C666) GS_T_LOAD(0, _nLoad32(&s, r[13] + 8, pc)); GS_T_NEXT(0x0800C668); // ldr r0, [sp, #8]
	GS_T(0x0800C668) GS_T_LOAD(2, _nLoad8(&s, r[0], pc)); GS_T_NEXT(0x0800C66A); // ldrb r2, [r0, #0]
	GS_T(0x0800C66A) r[3] = _nNz(&s, 1); GS_T_NEXT(0x0800C66C); // movs r3, #1
	GS_T(0x0800C66C) r[3] = _nNz(&s, r[3] & r[2]); GS_T_NEXT(0x0800C66E); // ands r3, r2
	GS_T(0x0800C66E) _nSub(&s, r[3], 0); GS_T_NEXT(0x0800C670); // cmp r3, #0
	GS_T(0x0800C670) GS_T_BRX(!s.z, 0x0800C674, 0x0800C672); // bne (interpreter)
	GS_T(0x0800C672) GS_T_B(0x0800C742); // b
	GS_T(0x0800C742) GS_T_LOAD(3, _nLoad32(&s, r[13] + 8, pc)); GS_T_NEXT(0x0800C744); // ldr r3, [sp, #8]
	GS_T(0x0800C744) GS_T_LOAD(2, _nLoad8(&s, r[3], pc)); GS_T_NEXT(0x0800C746); // ldrb r2, [r3, #0]
	GS_T(0x0800C746) r[3] = _nNz(&s, 2); GS_T_NEXT(0x0800C748); // movs r3, #2
	GS_T(0x0800C748) r[3] = _nNz(&s, r[3] & r[2]); GS_T_NEXT(0x0800C74A); // ands r3, r2
	GS_T(0x0800C74A) _nSub(&s, r[3], 0); GS_T_NEXT(0x0800C74C); // cmp r3, #0
	GS_T(0x0800C74C) GS_T_BR(s.z, 0x0800C78A, 0x0800C74E); // beq
	GS_T(0x0800C74E) GS_T_LOAD(4, _nLoad32(&s, r[6] + 20, pc)); GS_T_NEXT(0x0800C750); // ldr r4, [r6, #20]
	GS_T(0x0800C750) GS_T_LOAD(0, _nLoad32(&s, r[13] + 24, pc)); GS_T_NEXT(0x0800C752); // ldr r0, [sp, #24]
	GS_T(0x0800C752) GS_T_STORE(r[13] + 16, r[4]); GS_T_NEXT(0x0800C754); // str r4, [sp, #16]
	GS_T(0x0800C754) _nSub(&s, r[0], r[4]); GS_T_NEXT(0x0800C756); // cmp r0, r4
	GS_T(0x0800C756) GS_T_BRS(_nLe(&s), 0x0800C760, 0x0800C758); // ble (else interpreter)
	GS_T(0x0800C760) GS_T_LOAD(0, _nLoad32(&s, r[6] + 40, pc)); GS_T_NEXT(0x0800C762); // ldr r0, [r6, #40]
	GS_T(0x0800C762) _nSub(&s, r[0], 0); GS_T_NEXT(0x0800C764); // cmp r0, #0
	GS_T(0x0800C764) GS_T_BRS(_nGe(&s), 0x0800C78A, 0x0800C766); // bge (else interpreter)
	GS_T(0x0800C78A) GS_T_LOAD(3, _nLoad32(&s, r[13] + 8, pc)); GS_T_NEXT(0x0800C78C); // ldr r3, [sp, #8]
	GS_T(0x0800C78C) GS_T_LOAD(2, _nLoad8(&s, r[3], pc)); GS_T_NEXT(0x0800C78E); // ldrb r2, [r3, #0]
	GS_T(0x0800C78E) r[3] = _nNz(&s, 4); GS_T_NEXT(0x0800C790); // movs r3, #4
	GS_T(0x0800C790) r[3] = _nNz(&s, r[3] & r[2]); GS_T_NEXT(0x0800C792); // ands r3, r2
	GS_T(0x0800C792) _nSub(&s, r[3], 0); GS_T_NEXT(0x0800C794); // cmp r3, #0
	GS_T(0x0800C794) GS_T_BRS(s.z, 0x0800C7D6, 0x0800C796); // beq (else interpreter)
	// Position += velocity.
	GS_T(0x0800C7D6) GS_T_LOAD(3, _nLoad32(&s, r[6] + 36, pc)); GS_T_NEXT(0x0800C7D8); // ldr r3, [r6, #36]
	GS_T(0x0800C7D8) GS_T_LOAD(4, _nLoad32(&s, r[13] + 28, pc)); GS_T_NEXT(0x0800C7DA); // ldr r4, [sp, #28]
	GS_T(0x0800C7DA) r[4] = _nAdd(&s, r[4], r[3]); GS_T_NEXT(0x0800C7DC); // adds r4, r4, r3
	GS_T(0x0800C7DC) GS_T_STORE(r[13] + 28, r[4]); GS_T_NEXT(0x0800C7DE); // str r4, [sp, #28]
	GS_T(0x0800C7DE) GS_T_LOAD(0, _nLoad32(&s, r[13] + 24, pc)); GS_T_NEXT(0x0800C7E0); // ldr r0, [sp, #24]
	GS_T(0x0800C7E0) GS_T_LOAD(3, _nLoad32(&s, r[6] + 40, pc)); GS_T_NEXT(0x0800C7E2); // ldr r3, [r6, #40]
	GS_T(0x0800C7E2) r[0] = _nAdd(&s, r[0], r[3]); GS_T_NEXT(0x0800C7E4); // adds r0, r0, r3
	GS_T(0x0800C7E4) GS_T_STORE(r[13] + 24, r[0]); GS_T_NEXT(0x0800C7E6); // str r0, [sp, #24]
	GS_T(0x0800C7E6) GS_T_LOAD(1, _nLoad32(&s, r[13] + 20, pc)); GS_T_NEXT(0x0800C7E8); // ldr r1, [sp, #20]
	GS_T(0x0800C7E8) GS_T_LOAD(3, _nLoad32(&s, r[6] + 44, pc)); GS_T_NEXT(0x0800C7EA); // ldr r3, [r6, #44]
	GS_T(0x0800C7EA) r[1] = _nAdd(&s, r[1], r[3]); GS_T_NEXT(0x0800C7EC); // adds r1, r1, r3
	GS_T(0x0800C7EC) GS_T_STORE(r[13] + 20, r[1]); GS_T_NEXT(0x0800C7EE); // str r1, [sp, #20]
	GS_T(0x0800C7EE) GS_T_LOAD(3, _nLoad32(&s, r[13] + 4, pc)); GS_T_NEXT(0x0800C7F0); // ldr r3, [sp, #4]
	GS_T(0x0800C7F0) GS_T_LOAD(2, _nLoad8(&s, r[3] + 4, pc)); GS_T_NEXT(0x0800C7F2); // ldrb r2, [r3, #4]
	GS_T(0x0800C7F2) r[3] = _nNz(&s, 128); GS_T_NEXT(0x0800C7F4); // movs r3, #128
	GS_T(0x0800C7F4) r[3] = _nNz(&s, r[3] & r[2]); GS_T_NEXT(0x0800C7F6); // ands r3, r2
	GS_T(0x0800C7F6) _nSub(&s, r[3], 0); GS_T_NEXT(0x0800C7F8); // cmp r3, #0
	GS_T(0x0800C7F8) GS_T_BRS(s.z, 0x0800C81C, 0x0800C7FA); // beq (else interpreter)
	GS_T(0x0800C81C) GS_T_LOAD(1, _nLoad32(&s, r[13], pc)); GS_T_NEXT(0x0800C81E); // ldr r1, [sp, #0]
	GS_T(0x0800C81E) GS_T_LOAD(3, _nLoad8(&s, r[1], pc)); GS_T_NEXT(0x0800C820); // ldrb r3, [r1, #0]
	GS_T(0x0800C820) _nSub(&s, r[3], 17); GS_T_NEXT(0x0800C822); // cmp r3, #17
	GS_T(0x0800C822) GS_T_BRX(s.z, 0x0800C842, 0x0800C824); // beq (interpreter)
	GS_T(0x0800C824) _nSub(&s, r[3], 17); GS_T_NEXT(0x0800C826); // cmp r3, #17
	GS_T(0x0800C826) GS_T_BRX(_nGt(&s), 0x0800C82E, 0x0800C828); // bgt (interpreter)
	GS_T(0x0800C828) _nSub(&s, r[3], 16); GS_T_NEXT(0x0800C82A); // cmp r3, #16
	GS_T(0x0800C82A) GS_T_BRX(s.z, 0x0800C834, 0x0800C82C); // beq (interpreter)
	GS_T(0x0800C82C) GS_T_B(0x0800C87A); // b
	GS_T(0x0800C87A) GS_T_LOAD(2, _nLoad32(&s, r[13] + 12, pc)); GS_T_NEXT(0x0800C87C); // ldr r2, [sp, #12]
	GS_T(0x0800C87C) _nSub(&s, r[2], 0); GS_T_NEXT(0x0800C87E); // cmp r2, #0
	GS_T(0x0800C87E) GS_T_BRS(s.z, 0x0800C8B0, 0x0800C880); // beq (else interpreter)
	GS_T(0x0800C8B0) GS_T_LOAD(0, _nLoad32(&s, r[13] + 28, pc)); GS_T_NEXT(0x0800C8B2); // ldr r0, [sp, #28]
	GS_T(0x0800C8B2) GS_T_STORE(r[6] + 8, r[0]); GS_T_NEXT(0x0800C8B4); // str r0, [r6, #8]
	GS_T(0x0800C8B4) GS_T_LOAD(1, _nLoad32(&s, r[13] + 24, pc)); GS_T_NEXT(0x0800C8B6); // ldr r1, [sp, #24]
	GS_T(0x0800C8B6) GS_T_STORE(r[6] + 12, r[1]); GS_T_NEXT(0x0800C8B8); // str r1, [r6, #12]
	GS_T(0x0800C8B8) GS_T_LOAD(2, _nLoad32(&s, r[13] + 20, pc)); GS_T_NEXT(0x0800C8BA); // ldr r2, [sp, #20]
	GS_T(0x0800C8BA) GS_T_STORE(r[6] + 16, r[2]); GS_T_NEXT(0x0800C8BC); // str r2, [r6, #16]
	GS_T(0x0800C8BC) GS_T_LOAD(3, _nLoad32(&s, r[13] + 4, pc)); GS_T_NEXT(0x0800C8BE); // ldr r3, [sp, #4]
	GS_T(0x0800C8BE) GS_T_LOAD(2, _nLoad8(&s, r[3] + 5, pc)); GS_T_NEXT(0x0800C8C0); // ldrb r2, [r3, #5]
	GS_T(0x0800C8C0) r[3] = _nNz(&s, 1); GS_T_NEXT(0x0800C8C2); // movs r3, #1
	GS_T(0x0800C8C2) r[3] = _nNz(&s, r[3] & r[2]); GS_T_NEXT(0x0800C8C4); // ands r3, r2
	GS_T(0x0800C8C4) _nSub(&s, r[3], 0); GS_T_NEXT(0x0800C8C6); // cmp r3, #0
	GS_T(0x0800C8C6) GS_T_BR(s.z, 0x0800C8FE, 0x0800C8C8); // beq next
	GS_T(0x0800C8C8) GS_T_LOAD(4, _nLoad32(&s, r[6] + 36, pc)); GS_T_NEXT(0x0800C8CA); // ldr r4, [r6, #36]
	GS_T(0x0800C8CA) GS_T_STORE(r[13] + 28, r[4]); GS_T_NEXT(0x0800C8CC); // str r4, [sp, #28]
	GS_T(0x0800C8CC) GS_T_LOAD(0, _nLoad32(&s, r[6] + 44, pc)); GS_T_NEXT(0x0800C8CE); // ldr r0, [r6, #44]
	GS_T(0x0800C8CE) GS_T_STORE(r[13] + 20, r[0]); GS_T_NEXT(0x0800C8D0); // str r0, [sp, #20]
	GS_T(0x0800C8D0) _nSub(&s, r[4], 0); GS_T_NEXT(0x0800C8D2); // cmp r4, #0
	GS_T(0x0800C8D2) GS_T_BRX(!s.z, 0x0800C8D8, 0x0800C8D4); // bne (interpreter)
	GS_T(0x0800C8D4) _nSub(&s, r[0], 0); GS_T_NEXT(0x0800C8D6); // cmp r0, #0
	GS_T(0x0800C8D6) GS_T_BRS(s.z, 0x0800C8FE, 0x0800C8D8); // beq next (else interpreter)
	// Next slot (walk B's skip).
	GS_T(0x0800C8FE) GS_T_LOAD(1, _nLoad32(&s, r[13] + 32, pc)); GS_T_NEXT(0x0800C900); // ldr r1, [sp, #32]
	GS_T(0x0800C900) GS_T_LOAD(2, _nLoad32(&s, r[13] + 4, pc)); GS_T_NEXT(0x0800C902); // ldr r2, [sp, #4]
	GS_T(0x0800C902) GS_T_LOAD(3, _nLoad32(&s, r[13], pc)); GS_T_NEXT(0x0800C904); // ldr r3, [sp, #0]
	GS_T(0x0800C904) r[1] = _nSub(&s, r[1], 1); GS_T_NEXT(0x0800C906); // subs r1, #1
	GS_T(0x0800C906) r[2] = _nAdd(&s, r[2], 112); GS_T_NEXT(0x0800C908); // adds r2, #112
	GS_T(0x0800C908) r[3] = _nAdd(&s, r[3], 112); GS_T_NEXT(0x0800C90A); // adds r3, #112
	GS_T(0x0800C90A) GS_T_STORE(r[13] + 32, r[1]); GS_T_NEXT(0x0800C90C); // str r1, [sp, #32]
	GS_T(0x0800C90C) GS_T_STORE(r[13] + 4, r[2]); GS_T_NEXT(0x0800C90E); // str r2, [sp, #4]
	GS_T(0x0800C90E) GS_T_STORE(r[13], r[3]); GS_T_NEXT(0x0800C910); // str r3, [sp, #0]
	GS_T(0x0800C910) r[6] = _nAdd(&s, r[6], 112); GS_T_NEXT(0x0800C912); // adds r6, #112
	GS_T(0x0800C912) _nSub(&s, r[1], 0); GS_T_NEXT(0x0800C914); // cmp r1, #0
	GS_T(0x0800C914) GS_T_BRX(!_nGe(&s), 0x0800C918, 0x0800C916); // blt (the end: interpreter)
	GS_T(0x0800C916) GS_T_B(0x0800C2F0); // b head
	// The call thunk the dispatch uses: bx r3, here only to Thumb code in
	// this ROM region (anything else is left to the interpreter).
	GS_T(0x08007350)
		if (r[3] == 0x030001D8u && (r[ARM_LR] & 1) && (r[ARM_LR] >> BASE_OFFSET) == (pc >> BASE_OFFSET) && GS_ACT_IW()) {
			if (!_nIsqrtCall(&s, nextEvent)) {
				goto out;
			}
			GS_T_DISP(r[ARM_LR] & ~1u);
		}
		if (r[3] == 0x020082CDu && _actEwCmdOk(&s)) {
			_nBxThumb(&s, r[3]);
			GS_T_GO(0x020082CC);
		}
		if (!(r[3] & 1) || (r[3] >> BASE_OFFSET) != (pc >> BASE_OFFSET)) {
			goto out;
		}
		_nBranch(&s, true);
		GS_T_DISP(r[3] & ~1u);
	// The world map's command in EWRAM (checked at the thunk above), back to
	// the ROM with bx lr.
	GS_T(0x020082CC) GS_T_LOAD(3, _nLoad32(&s, 0x020082ECu, pc)); GS_T_NEXT(0x020082CE); // ldr r3, [pc, #28]
	GS_T(0x020082CE) r[1] = _nNz(&s, 141); GS_T_NEXT(0x020082D0); // movs r1, #141
	GS_T(0x020082D0) GS_T_LOAD(2, _nLoad32(&s, r[3], pc)); GS_T_NEXT(0x020082D2); // ldr r2, [r3, #0]
	GS_T(0x020082D2) r[1] = _nLsl(&s, r[1], 1); GS_T_NEXT(0x020082D4); // lsls r1, r1, #1
	GS_T(0x020082D4) r[2] = _nAdd(&s, r[2], r[1]); GS_T_NEXT(0x020082D6); // adds r2, r2, r1
	GS_T(0x020082D6) GS_T_LOAD(3, _nLoad32(&s, r[0] + 80, pc)); GS_T_NEXT(0x020082D8); // ldr r3, [r0, #80]
	GS_T(0x020082D8) GS_T_LOAD(2, _nLoad16(&s, r[2], pc)); GS_T_NEXT(0x020082DA); // ldrh r2, [r2, #0]
	GS_T(0x020082DA) GS_T_LOAD(1, _nLoad32(&s, 0x020082E8u, pc)); GS_T_NEXT(0x020082DC); // ldr r1, [pc, #12]
	GS_T(0x020082DC) // strh r2, [r3, #30] (never onto the code run here)
		if (r[3] + 30 - 0x020082CCu < 0x24u) {
			goto out;
		}
		GS_T_STORE16(r[3] + 30, r[2]);
		GS_T_NEXT(0x020082DE);
	GS_T(0x020082DE) r[3] = _nAdd(&s, r[3], 38); GS_T_NEXT(0x020082E0); // adds r3, #38
	GS_T(0x020082E0) // strb r1, [r3, #0]
		if (r[3] - 0x020082CCu < 0x24u) {
			goto out;
		}
		s.undo = 0;
		_nStore8(&s, r[3], r[1], pc);
		if (s.fail) {
			goto out;
		}
		GS_T_NEXT(0x020082E2);
	GS_T(0x020082E2) r[0] = _nNz(&s, 1); GS_T_NEXT(0x020082E4); // movs r0, #1
	GS_T(0x020082E4) // bx lr
		if (!_nBxThumb(&s, r[ARM_LR])) {
			goto out;
		}
		GS_T_DISP(r[ARM_LR] & ~1u);
	// The most common command (the world map's actors): runs the function the
	// script names next (from EWRAM there: left to the interpreter at the
	// thunk) and, when it returns non-zero, ends the actor's commands.
	GS_T(0x0800CEA4) // push {r5, r6, lr}
		s.undo = 0;
		if (!_nPush(&s, (1 << 5) | (1 << 6) | (1 << ARM_LR), pc)) {
			goto out;
		}
		GS_T_NEXT(0x0800CEA6);
	GS_T(0x0800CEA6) r[5] = _nAdd(&s, r[0], 0); GS_T_NEXT(0x0800CEA8); // adds r5, r0, #0
	GS_T(0x0800CEA8) r[1] = _nNz(&s, 4); GS_T_NEXT(0x0800CEAA); // movs r1, #4
	GS_T(0x0800CEAA) GS_T_LOAD(6, _nLoad16s(&s, r[5] + r[1], pc)); GS_T_NEXT(0x0800CEAC); // ldrsh r6, [r5, r1]
	GS_T(0x0800CEAC) GS_T_LOAD(2, _nLoad32(&s, r[5], pc)); GS_T_NEXT(0x0800CEAE); // ldr r2, [r5, #0]
	GS_T(0x0800CEAE) r[3] = _nLsl(&s, r[6], 2); GS_T_NEXT(0x0800CEB0); // lsls r3, r6, #2
	GS_T(0x0800CEB0) r[3] = _nAdd(&s, r[3], r[2]); GS_T_NEXT(0x0800CEB2); // adds r3, r3, r2
	GS_T(0x0800CEB2) GS_T_LOAD(3, _nLoadAny32(&s, r[3] + 4, pc)); GS_T_NEXT(0x0800CEB4); // ldr r3, [r3, #4]
	GS_T(0x0800CEB4) GS_T_BL1(); GS_T_NEXT(0x0800CEB6); // bl 0x08007350
	GS_T(0x0800CEB6) GS_T_BL2();
	GS_T(0x0800CEB8) _nSub(&s, r[0], 0); GS_T_NEXT(0x0800CEBA); // cmp r0, #0
	GS_T(0x0800CEBA) GS_T_BRX(s.z, 0x0800CEC0, 0x0800CEBC); // beq (interpreter)
	GS_T(0x0800CEBC) r[0] = _nNz(&s, 0); GS_T_NEXT(0x0800CEBE); // movs r0, #0
	GS_T(0x0800CEBE) GS_T_B(0x0800CED0); // b
	GS_T(0x0800CED0) // pop {r5, r6}
		if (!_nPop(&s, (1 << 5) | (1 << 6), pc)) {
			goto out;
		}
		GS_T_NEXT(0x0800CED2);
	GS_T(0x0800CED2) // pop {r1}
		if (!_nPop(&s, 1 << 1, pc)) {
			goto out;
		}
		GS_T_NEXT(0x0800CED4);
	GS_T(0x0800CED4) // bx r1: back to the dispatch loop (Thumb, this region)
		if (!(r[1] & 1) || (r[1] >> BASE_OFFSET) != (pc >> BASE_OFFSET)) {
			goto out;
		}
		_nBranch(&s, true);
		GS_T_DISP(r[1] & ~1u);
	}
out:
	if (!steps) {
		return false;
	}
	_nerCommit(cpu, &s, pc);
	++gsActorEntries;
	gsActorSteps += steps;
	return true;
}

/* The world map's actor visibility pass (EWRAM 0x020085F4-0x02008688, an
 * overlay; GS1 Spain): for each actor index r6 up to 65 it looks the actor up
 * (bl 0x0200C464 -> ldr/bx thunks 0x0200C464 (EWRAM) and 0x0808F400 -> the
 * ROM lookup 0x08090A24) and, when its x (+8) / z (+16) are outside
 * [sp+4, fp] / [r9, sl], clears its byte +84. ~58 actors a frame, ~35
 * interpreted instructions each; an on-screen actor (0x02008620) and the
 * end (0x0200868A) are left to the interpreter.
 *
 * Exact like the update above, plus the region changes: a bx between EWRAM
 * and ROM costs its own 1 + S16 at the old region's timing and the refill at
 * the new one's, and switches the active region there and then, as
 * ThumbWritePC does (the prefetch stall only applies while running from
 * ROM). The ROM half is checked once per ROM; the EWRAM code every entry. */
#define GS_VIS_SUM 0xFAC13021u

unsigned gsVisEntries = 0;
unsigned gsVisSteps = 0;

static bool _visCodeOk(struct GBA* gba) {
	static const void* checkedRom;
	static bool ok;
	if (checkedRom != gsRomKey) {
		checkedRom = gsRomKey;
		ok = false;
		if (gsRomGame == GS_GAME_SPAIN && gba->memory.romSize >= 0x090A40) {
			const uint8_t* rom = (const uint8_t*) gba->memory.rom;
			uint32_t h = 0;
			uint32_t i;
			for (i = 0x08F400; i < 0x08F408; ++i) {
				h = h * 31 + rom[i];
			}
			for (i = 0x090A24; i < 0x090A40; ++i) {
				h = h * 31 + rom[i];
			}
			ok = h == GS_VIS_SUM;
		}
	}
	if (!ok) {
		return false;
	}
	const uint8_t* wram = (const uint8_t*) gba->memory.wram;
	return gsSig16(wram + 0x85F4, 22) == 0xAF43B17Eu && gsSig16(wram + 0x8684, 3) == 0x4E3FD51Au &&
	    gsSig16(wram + 0xC464, 2) == 0x727ED124u;
}

// Called (arm.c) at the pass's PCs, its thunks' and the lookup's.
__attribute__((noinline)) bool gsTryVisJump(struct ARMCore* cpu) {
	GS_NAT_GATE(20);
	struct GBA* gba = (struct GBA*) cpu->master;
	uint32_t pc = cpu->gprs[ARM_PC] - WORD_SIZE_THUMB;
	if (!_nerUsable(cpu, pc) || !_visCodeOk(gba)) {
		return false;
	}
	struct GsNer s;
	_nerStart(cpu, &s);
	uint32_t* r = s.r;
	const int32_t nextEvent = cpu->nextEvent;
	unsigned steps = 0;
	uint32_t v;
dispatch:
	switch (pc) {
	default:
		goto out;
	GS_T(0x020085F4) r[0] = _nAdd(&s, r[6], 0); GS_T_NEXT(0x020085F6); // adds r0, r6, #0
	GS_T(0x020085F6) r[ARM_LR] = 0x020085FAu + (3u << 12); _nAlu(&s); GS_T_NEXT(0x020085F8); // bl 0x0200C464
	GS_T(0x020085F8) {
		uint32_t target = r[ARM_LR] + (0x735u << 1);
		r[ARM_LR] = 0x020085FBu;
		_nBranch(&s, true);
		GS_T_DISP(target);
	}
	GS_T(0x0200C464) GS_T_LOAD(4, _nLoad32(&s, 0x0200C468u, pc)); GS_T_NEXT(0x0200C466); // ldr r4, [pc, #0]
	GS_T(0x0200C466) // bx r4
		if (!_nBxThumb(&s, r[4])) {
			goto out;
		}
		GS_T_DISP(r[4] & ~1u);
	GS_T(0x0808F400) GS_T_LOAD(4, _nRom32(&s, 0x0808F404u)); GS_T_NEXT(0x0808F402); // ldr r4, [pc, #0]
	GS_T(0x0808F402) // bx r4
		if (!_nBxThumb(&s, r[4])) {
			goto out;
		}
		GS_T_DISP(r[4] & ~1u);
	// The lookup: r0 = index < 192 ? [[0x03001EBC] + 20 + 4 * index] : 0.
	GS_T(0x08090A24) // push {lr}
		s.undo = 0;
		if ((r[ARM_SP] >> BASE_OFFSET) != GBA_REGION_IWRAM || !_nPush(&s, 1 << ARM_LR, pc)) {
			goto out;
		}
		GS_T_NEXT(0x08090A26);
	GS_T(0x08090A26) GS_T_LOAD(3, _nRom32(&s, 0x08090A3Cu)); GS_T_NEXT(0x08090A28); // ldr r3, =0x03001EBC
	GS_T(0x08090A28) GS_T_LOAD(2, _nLoad32(&s, r[3], pc)); GS_T_NEXT(0x08090A2A); // ldr r2, [r3, #0]
	GS_T(0x08090A2A) _nSub(&s, r[0], 191); GS_T_NEXT(0x08090A2C); // cmp r0, #191
	GS_T(0x08090A2C) GS_T_BR(!s.c || s.z, 0x08090A32, 0x08090A2E); // bls
	GS_T(0x08090A2E) r[0] = _nNz(&s, 0); GS_T_NEXT(0x08090A30); // movs r0, #0
	GS_T(0x08090A30) GS_T_B(0x08090A38); // b
	GS_T(0x08090A32) r[3] = _nLsl(&s, r[0], 2); GS_T_NEXT(0x08090A34); // lsls r3, r0, #2
	GS_T(0x08090A34) r[3] = _nAdd(&s, r[3], 20); GS_T_NEXT(0x08090A36); // adds r3, #20
	GS_T(0x08090A36) GS_T_LOAD(0, _nLoad32(&s, r[2] + r[3], pc)); GS_T_NEXT(0x08090A38); // ldr r0, [r2, r3]
	GS_T(0x08090A38) // pop {r1}
		if (!_nPop(&s, 1 << 1, pc)) {
			goto out;
		}
		GS_T_NEXT(0x08090A3A);
	GS_T(0x08090A3A) // bx r1
		if (!_nBxThumb(&s, r[1])) {
			goto out;
		}
		GS_T_DISP(r[1] & ~1u);
	// Back in the pass.
	GS_T(0x020085FA) r[5] = _nAdd(&s, r[0], 0); GS_T_NEXT(0x020085FC); // adds r5, r0, #0
	GS_T(0x020085FC) _nSub(&s, r[5], 0); GS_T_NEXT(0x020085FE); // cmp r5, #0
	GS_T(0x020085FE) GS_T_BR(s.z, 0x02008684, 0x02008600); // beq next
	GS_T(0x02008600) GS_T_LOAD(3, _nLoad32(&s, r[5] + 8, pc)); GS_T_NEXT(0x02008602); // ldr r3, [r5, #8]
	GS_T(0x02008602) GS_T_LOAD(1, _nLoad32(&s, r[ARM_SP] + 4, pc)); GS_T_NEXT(0x02008604); // ldr r1, [sp, #4]
	GS_T(0x02008604) GS_T_LOAD(2, _nLoad32(&s, r[5] + 16, pc)); GS_T_NEXT(0x02008606); // ldr r2, [r5, #16]
	GS_T(0x02008606) _nSub(&s, r[3], r[1]); GS_T_NEXT(0x02008608); // cmp r3, r1
	GS_T(0x02008608) GS_T_BR(s.n != s.v, 0x02008616, 0x0200860A); // blt off
	GS_T(0x0200860A) _nSub(&s, r[3], r[11]); GS_T_NEXT(0x0200860C); // cmp r3, fp
	GS_T(0x0200860C) GS_T_BR(_nGt(&s), 0x02008616, 0x0200860E); // bgt off
	GS_T(0x0200860E) _nSub(&s, r[2], r[9]); GS_T_NEXT(0x02008610); // cmp r2, r9
	GS_T(0x02008610) GS_T_BR(s.n != s.v, 0x02008616, 0x02008612); // blt off
	GS_T(0x02008612) _nSub(&s, r[2], r[10]); GS_T_NEXT(0x02008614); // cmp r2, sl
	GS_T(0x02008614) GS_T_BRX(_nLe(&s), 0x02008620, 0x02008616); // ble on screen (interpreter)
	GS_T(0x02008616) r[2] = _nAdd(&s, r[5], 0); GS_T_NEXT(0x02008618); // adds r2, r5, #0
	GS_T(0x02008618) r[2] = _nAdd(&s, r[2], 84); GS_T_NEXT(0x0200861A); // adds r2, #84
	GS_T(0x0200861A) r[3] = _nNz(&s, 0); GS_T_NEXT(0x0200861C); // movs r3, #0
	GS_T(0x0200861C) // strb r3, [r2, #0] (never onto the code run here)
		if (r[2] - 0x020085F4u < 0x96u || r[2] - 0x0200C464u < 4u) {
			goto out;
		}
		s.undo = 0;
		_nStore8(&s, r[2], r[3], pc);
		if (s.fail) {
			goto out;
		}
		GS_T_NEXT(0x0200861E);
	GS_T(0x0200861E) GS_T_B(0x02008684); // b next
	GS_T(0x02008684) r[6] = _nAdd(&s, r[6], 1); GS_T_NEXT(0x02008686); // adds r6, #1
	GS_T(0x02008686) _nSub(&s, r[6], 65); GS_T_NEXT(0x02008688); // cmp r6, #65
	GS_T(0x02008688) GS_T_BRS(!s.c || s.z, 0x020085F4, 0x0200868A); // bls head (the end: interpreter)
	}
out:
	if (!steps) {
		return false;
	}
	_nerCommit(cpu, &s, pc);
	++gsVisEntries;
	gsVisSteps += steps;
	return true;
}
#undef GS_T
#undef GS_T_NEXT
#undef GS_T_STOP
#undef GS_T_GO
#undef GS_T_LEAVE
#undef GS_T_DISP
#undef GS_T_B
#undef GS_T_BR
#undef GS_T_BRX
#undef GS_T_BRS
#undef GS_T_LOAD
#undef GS_T_STORE
#undef GS_T_STORE16
#undef GS_T_BL1
#undef GS_T_BL2
#undef GS_ACT_IW
#undef GS_ACT_IWRAM_CALLS

#ifdef GS_PERF_LOG
// actab.on (perf builds, at each check start, video.c): the checks cycle
// through variants of one build for an A/B. The file holds a digit k, then
// optionally hex masks m1..mn of GS_NAT_GATE indexes (default one, the actor
// update's 19): check k = 0 runs everything, k = i turns mi's natives off;
// k steps to (k + 1) % (n + 1) each time. Noted in determinism.log as
// "# actab k=... off=...".
uint32_t gsNatAbMask(void) {
	uint32_t mask = ~0u;
	FILE* ab = fopen("sdmc:/3ds/mgba/actab.on", "r+");
	if (!ab) {
		return mask;
	}
	int k = fgetc(ab) - '0';
	unsigned gates[9];
	int n = 0;
	while (n < 9 && fscanf(ab, " %x", &gates[n]) == 1) {
		++n;
	}
	if (!n) {
		gates[0] = 1u << 19;
		n = 1;
	}
	if (k < 0 || k > n) {
		k = 0;
	}
	rewind(ab);
	fputc('0' + (k + 1) % (n + 1), ab);
	fclose(ab);
	unsigned off = k ? gates[k - 1] : 0;
	mask &= ~off;
	FILE* f = fopen("sdmc:/3ds/mgba/determinism.log", "a");
	if (f) {
		fprintf(f, "# actab k=%d off=%x\n", k, off);
		fclose(f);
	}
	return mask;
}
#endif
