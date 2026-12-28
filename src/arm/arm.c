/* Copyright (c) 2013-2014 Jeffrey Pfau
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#include <mgba/internal/arm/arm.h>

#include <mgba/internal/arm/isa-arm.h>
#include <mgba/internal/arm/isa-inlines.h>
#include <mgba/internal/arm/isa-thumb.h>

#include "../gba/gs_rom.h"


void ARMSetPrivilegeMode(struct ARMCore* cpu, enum PrivilegeMode mode) {
	if (mode == cpu->privilegeMode) {
		// Not switching modes after all
		return;
	}

	enum RegisterBank newBank = ARMSelectBank(mode);
	enum RegisterBank oldBank = ARMSelectBank(cpu->privilegeMode);
	if (newBank != oldBank) {
		// Switch banked registers
		if (mode == MODE_FIQ || cpu->privilegeMode == MODE_FIQ) {
			int oldFIQBank = oldBank == BANK_FIQ;
			int newFIQBank = newBank == BANK_FIQ;
			cpu->bankedRegisters[oldFIQBank][2] = cpu->gprs[8];
			cpu->bankedRegisters[oldFIQBank][3] = cpu->gprs[9];
			cpu->bankedRegisters[oldFIQBank][4] = cpu->gprs[10];
			cpu->bankedRegisters[oldFIQBank][5] = cpu->gprs[11];
			cpu->bankedRegisters[oldFIQBank][6] = cpu->gprs[12];
			cpu->gprs[8] = cpu->bankedRegisters[newFIQBank][2];
			cpu->gprs[9] = cpu->bankedRegisters[newFIQBank][3];
			cpu->gprs[10] = cpu->bankedRegisters[newFIQBank][4];
			cpu->gprs[11] = cpu->bankedRegisters[newFIQBank][5];
			cpu->gprs[12] = cpu->bankedRegisters[newFIQBank][6];
		}
		cpu->bankedRegisters[oldBank][0] = cpu->gprs[ARM_SP];
		cpu->bankedRegisters[oldBank][1] = cpu->gprs[ARM_LR];
		cpu->gprs[ARM_SP] = cpu->bankedRegisters[newBank][0];
		cpu->gprs[ARM_LR] = cpu->bankedRegisters[newBank][1];

		cpu->bankedSPSRs[oldBank] = cpu->spsr.packed;
		cpu->spsr.packed = cpu->bankedSPSRs[newBank];
	}
	cpu->privilegeMode = mode;
}

void ARMInit(struct ARMCore* cpu) {
	memset(cpu->cp, 0, sizeof(cpu->cp));
	cpu->master->init(cpu, cpu->master);
	size_t i;
	for (i = 0; i < cpu->numComponents; ++i) {
		if (cpu->components[i] && cpu->components[i]->init) {
			cpu->components[i]->init(cpu, cpu->components[i]);
		}
	}
}

void ARMDeinit(struct ARMCore* cpu) {
	if (cpu->master->deinit) {
		cpu->master->deinit(cpu->master);
	}
	size_t i;
	for (i = 0; i < cpu->numComponents; ++i) {
		if (cpu->components[i] && cpu->components[i]->deinit) {
			cpu->components[i]->deinit(cpu->components[i]);
		}
	}
}

void ARMSetComponents(struct ARMCore* cpu, struct mCPUComponent* master, int extra, struct mCPUComponent** extras) {
	cpu->master = master;
	cpu->numComponents = extra;
	cpu->components = extras;
}

void ARMHotplugAttach(struct ARMCore* cpu, size_t slot) {
	if (slot >= cpu->numComponents) {
		return;
	}
	cpu->components[slot]->init(cpu, cpu->components[slot]);
}

void ARMHotplugDetach(struct ARMCore* cpu, size_t slot) {
	if (slot >= cpu->numComponents) {
		return;
	}
	cpu->components[slot]->deinit(cpu->components[slot]);
}

void ARMReset(struct ARMCore* cpu) {
	int i;
	for (i = 0; i < 16; ++i) {
		cpu->gprs[i] = 0;
	}
	for (i = 0; i < 6; ++i) {
		cpu->bankedRegisters[i][0] = 0;
		cpu->bankedRegisters[i][1] = 0;
		cpu->bankedRegisters[i][2] = 0;
		cpu->bankedRegisters[i][3] = 0;
		cpu->bankedRegisters[i][4] = 0;
		cpu->bankedRegisters[i][5] = 0;
		cpu->bankedRegisters[i][6] = 0;
		cpu->bankedSPSRs[i] = 0;
	}

	cpu->privilegeMode = MODE_SYSTEM;
	cpu->cpsr.packed = MODE_SYSTEM;
	cpu->spsr.packed = 0;

	cpu->shifterOperand = 0;
	cpu->shifterCarryOut = 0;

	cpu->executionMode = MODE_THUMB;
	_ARMSetMode(cpu, MODE_ARM);
	ARMWritePC(cpu);

	cpu->cycles = 0;
	cpu->nextEvent = 0;
	cpu->halted = 0;

	cpu->irqh.reset(cpu);
}

void ARMRaiseIRQ(struct ARMCore* cpu) {
	if (cpu->cpsr.i) {
		return;
	}
#ifdef __3DS__
	// The handler may write IWRAM before the CPU gets back (gba/memory.c).
	extern uint32_t gsIwramWriteGen;
	++gsIwramWriteGen;
#endif
	union PSR cpsr = cpu->cpsr;
	int instructionWidth;
	if (cpu->executionMode == MODE_THUMB) {
		instructionWidth = WORD_SIZE_THUMB;
	} else {
		instructionWidth = WORD_SIZE_ARM;
	}
	ARMSetPrivilegeMode(cpu, MODE_IRQ);
	cpu->cpsr.priv = MODE_IRQ;
	cpu->gprs[ARM_LR] = cpu->gprs[ARM_PC] - instructionWidth + WORD_SIZE_ARM;
	cpu->gprs[ARM_PC] = BASE_IRQ;
	_ARMSetMode(cpu, MODE_ARM);
	cpu->cycles += ARMWritePC(cpu);
	cpu->spsr = cpsr;
	cpu->cpsr.i = 1;
	cpu->halted = 0;
}

void ARMRaiseSWI(struct ARMCore* cpu) {
	union PSR cpsr = cpu->cpsr;
	int instructionWidth;
	if (cpu->executionMode == MODE_THUMB) {
		instructionWidth = WORD_SIZE_THUMB;
	} else {
		instructionWidth = WORD_SIZE_ARM;
	}
	ARMSetPrivilegeMode(cpu, MODE_SUPERVISOR);
	cpu->cpsr.priv = MODE_SUPERVISOR;
	cpu->gprs[ARM_LR] = cpu->gprs[ARM_PC] - instructionWidth;
	cpu->gprs[ARM_PC] = BASE_SWI;
	_ARMSetMode(cpu, MODE_ARM);
	cpu->cycles += ARMWritePC(cpu);
	cpu->spsr = cpsr;
	cpu->cpsr.i = 1;
}

void ARMRaiseUndefined(struct ARMCore* cpu) {
	union PSR cpsr = cpu->cpsr;
	int instructionWidth;
	if (cpu->executionMode == MODE_THUMB) {
		instructionWidth = WORD_SIZE_THUMB;
	} else {
		instructionWidth = WORD_SIZE_ARM;
	}
	ARMSetPrivilegeMode(cpu, MODE_UNDEFINED);
	cpu->cpsr.priv = MODE_UNDEFINED;
	cpu->gprs[ARM_LR] = cpu->gprs[ARM_PC] - instructionWidth;
	cpu->gprs[ARM_PC] = BASE_UNDEF;
	_ARMSetMode(cpu, MODE_ARM);
	cpu->cycles += ARMWritePC(cpu);
	cpu->spsr = cpsr;
	cpu->cpsr.i = 1;
}

static const uint16_t conditionLut[16] = {
	0xF0F0, // EQ [-Z--]
	0x0F0F, // NE [-z--]
	0xCCCC, // CS [--C-]
	0x3333, // CC [--c-]
	0xFF00, // MI [N---]
	0x00FF, // PL [n---]
	0xAAAA, // VS [---V]
	0x5555, // VC [---v]
	0x0C0C, // HI [-zC-]
	0xF3F3, // LS [-Z--] || [--c-]
	0xAA55, // GE [N--V] || [n--v]
	0x55AA, // LT [N--v] || [n--V]
	0x0A05, // GT [Nz-V] || [nz-v]
	0xF5FA, // LE [-Z--] || [Nz-v] || [nz-V]
	0xFFFF, // AL [----]
	0x0000 // NV
};

static inline void ARMStep(struct ARMCore* cpu) {
	uint32_t opcode = cpu->prefetch[0];
	cpu->prefetch[0] = cpu->prefetch[1];
	cpu->gprs[ARM_PC] += WORD_SIZE_ARM;
	LOAD_32(cpu->prefetch[1], cpu->gprs[ARM_PC] & cpu->memory.activeMask, cpu->memory.activeRegion);

	unsigned condition = opcode >> 28;
	if (condition != 0xE) {
		unsigned flags = cpu->cpsr.flags >> 4;
		bool conditionMet = conditionLut[condition] & (1 << flags);
		if (!conditionMet) {
			cpu->cycles += ARM_PREFETCH_CYCLES;
			return;
		}
	}
	ARMInstruction instruction = _armTable[((opcode >> 16) & 0xFF0) | ((opcode >> 4) & 0x00F)];
	instruction(cpu, opcode);
}

static inline void ThumbStep(struct ARMCore* cpu) {
	uint32_t opcode = cpu->prefetch[0];
	cpu->prefetch[0] = cpu->prefetch[1];
	cpu->gprs[ARM_PC] += WORD_SIZE_THUMB;
	LOAD_16(cpu->prefetch[1], cpu->gprs[ARM_PC] & cpu->memory.activeMask, cpu->memory.activeRegion);
	ThumbInstruction instruction = _thumbTable[opcode >> 6];
	instruction(cpu, opcode);
}

void ARMRun(struct ARMCore* cpu) {
	while (cpu->cycles >= cpu->nextEvent) {
		cpu->irqh.processEvents(cpu);
	}
	if (cpu->executionMode == MODE_THUMB) {
		ThumbStep(cpu);
	} else {
		ARMStep(cpu);
	}
	while (cpu->cycles >= cpu->nextEvent) {
		cpu->irqh.processEvents(cpu);
	}
}

#ifdef __3DS__
extern void gsEntryWatch(struct ARMCore* cpu);
extern bool gsTryMemcpyLoopJump(struct ARMCore* cpu);
extern bool gsTryDecompJump(struct ARMCore* cpu);
extern bool gsTryGs2DecompJump(struct ARMCore* cpu);
extern uint32_t gsGs2Fmt2ResumePc;
extern bool gsTryBlendJump(struct ARMCore* cpu);
extern uint32_t gsBlendResumePc;
extern bool gsTryMixOutJump(struct ARMCore* cpu);
extern bool gsTryGs2Mix8Jump(struct ARMCore* cpu);
extern bool gsTryGs2OutJump(struct ARMCore* cpu);
extern bool gsTryGs2TriJump(struct ARMCore* cpu);
extern bool gsTryGs2TriSetupJump(struct ARMCore* cpu);
extern bool gsTryTileGatherJump(struct ARMCore* cpu);
extern bool gsTryGs2DeltaJump(struct ARMCore* cpu);
extern bool gsTryGs2DarkenJump(struct ARMCore* cpu);
extern bool gsTryGs2FlatJump(struct ARMCore* cpu);
extern bool gsTryGs2HalveJump(struct ARMCore* cpu);
extern bool gsTryGs2Mix4Jump(struct ARMCore* cpu);
extern bool gsTryFxJump(struct ARMCore* cpu);
extern void gsFxMarks(void (*mark)(uint32_t first, uint32_t last));
extern uint32_t gsFxLo, gsFxHi;
extern bool gsTryGs2SynthJump(struct ARMCore* cpu);
extern bool gsJitEnabled;
extern bool gsJitRun(struct ARMCore* cpu);
extern bool gsTrySynthJump(struct ARMCore* cpu);
extern bool gsTryMatJump(struct ARMCore* cpu);
extern bool gsTryOamScanJump(struct ARMCore* cpu);
extern bool gsTryLzJump(struct ARMCore* cpu);
extern bool gsTryTileCopyJump(struct ARMCore* cpu);
extern bool gsTryMul16Jump(struct ARMCore* cpu);
extern bool gsTryRowCopyJump(struct ARMCore* cpu);
extern bool gsTryKeyCopyJump(struct ARMCore* cpu);
extern bool gsTrySkipFillJump(struct ARMCore* cpu);
extern bool gsTryWordFillJump(struct ARMCore* cpu);
extern bool gsTryPalAddJump(struct ARMCore* cpu);
extern bool gsTryBackCopyJump(struct ARMCore* cpu);
extern bool gsTryDivJump(struct ARMCore* cpu);
extern bool gsTryFadeJump(struct ARMCore* cpu);
extern bool gsTryRunJump(struct ARMCore* cpu);
extern uint32_t gsRunResumePc;
extern bool gsTryParticleJump(struct ARMCore* cpu);
extern bool gsTryNereidaJump(struct ARMCore* cpu);
extern bool gsTryIconJump(struct ARMCore* cpu);
extern bool gsTrySlotScanJump(struct ARMCore* cpu);
extern bool gsTrySlotWalkJump(struct ARMCore* cpu);
extern bool gsTryActorJump(struct ARMCore* cpu);
extern bool gsTryVisJump(struct ARMCore* cpu);
// La Edad Perdida's generated native (gs_particles.c gsTryGs2GenJump).
#include "../gba/gs_gen/gs2_hooks.inc"
// ... and the same code in the English ROM (AGFE: gs2en.inc, moved there).
#include "../gba/gs_gen/gs2en_hooks.inc"
extern bool gsTryGs2GenJump(struct ARMCore* cpu);
#ifdef GS_GEN_BATTLE
// The generated battle natives: measured slower on the Old 3DS (icache,
// 2026-11-27/28); only for experiments (define GS_GEN_BATTLE, regenerate
// them with tools/gs3d/gen_from_prof.py + gen_native.py from your ROM).
#include "../gba/gs_gen/battle_hooks.inc"
#include "../gba/gs_gen/battle20_hooks.inc"
#endif
extern bool gsTryPalScaleJump(struct ARMCore* cpu);
extern bool gsTryPhysJump(struct ARMCore* cpu);
extern bool gsTrySinJump(struct ARMCore* cpu);
extern bool gsTryRandJump(struct ARMCore* cpu);
extern bool gsTryLineJump(struct ARMCore* cpu);
extern bool gsTryPackJump(struct ARMCore* cpu);
extern bool gsTryRecolJump(struct ARMCore* cpu);
extern bool gsTryNibbleJump(struct ARMCore* cpu);
extern bool gsTryNibbleRowJump(struct ARMCore* cpu);
extern bool gsTryNibbleTailJump(struct ARMCore* cpu);
extern bool gsTryDeadScanJump(struct ARMCore* cpu);
extern bool gsTryFillJump(struct ARMCore* cpu);
extern bool gsTryFindJump(struct ARMCore* cpu);
extern bool gsTryGlyphJump(struct ARMCore* cpu);
extern bool gsHleParticleEnabled;
#ifdef GS_HOST_TIME
// Host time per frame (gui-runner.c reads and resets it): run loop, event
// processing and each native family, in system ticks, with call counts so
// the cost of the tick reads themselves can be taken out.
#include <3ds/svc.h>
enum { GS_HT_LOOP, GS_HT_EV, GS_HT_BLEND, GS_HT_PART, GS_HT_MIX, GS_HT_FADE, GS_HT_N };
extern uint64_t gsHtTicks[GS_HT_N];
extern uint32_t gsHtCalls[GS_HT_N];
// Native calls that declined (returned false), kept apart. Only one call in
// 8 is timed (gsHtTimed*: how many of the counted ones were), so the tick
// reads disturb the natives less; gui-runner.c scales the times up.
extern uint64_t gsHtMissTicks[GS_HT_N];
extern uint32_t gsHtMissCalls[GS_HT_N];
extern uint32_t gsHtTimedCalls[GS_HT_N], gsHtTimedMiss[GS_HT_N];
extern uint32_t gsHtSteps;
static inline bool _gsHtCall(int k, bool (*fn)(struct ARMCore*), struct ARMCore* cpu) {
	// Pseudo-random pick: a fixed stride could keep landing on one kind of
	// call when they alternate.
	static uint32_t seq;
	seq = seq * 1664525u + 1013904223u;
	if (seq >> 29) {
		bool r = fn(cpu);
		if (r) {
			++gsHtCalls[k];
		} else {
			++gsHtMissCalls[k];
		}
		return r;
	}
	uint64_t t = svcGetSystemTick();
	bool r = fn(cpu);
	t = svcGetSystemTick() - t;
	if (r) {
		gsHtTicks[k] += t;
		++gsHtCalls[k];
		++gsHtTimedCalls[k];
	} else {
		gsHtMissTicks[k] += t;
		++gsHtMissCalls[k];
		++gsHtTimedMiss[k];
	}
	return r;
}
#define GS_HT_CALL(K, FN) _gsHtCall(K, FN, cpu)
#define GS_HT_STEP() ++gsHtSteps
#else
#define GS_HT_CALL(K, FN) FN(cpu)
#define GS_HT_STEP()
#endif
#if defined(GS_CODEPROF) || defined(GS_DIAGNOSTICS)
extern bool gsCodeProfOn;
extern void gsCodeProfStep(struct ARMCore* cpu);
#endif
#ifdef GS_DIAGNOSTICS
extern void gsMultiWatch(struct ARMCore* cpu);
extern void gsInvestigateWatch(struct ARMCore* cpu);
extern void gsValidateMemcpyLoop(struct ARMCore* cpu);
#endif

// One byte per ARM_PC >> 1 (masked), set for every ARM_PC that one of the
// Thumb loop's PC-keyed hooks takes: the other steps skip that whole chain
// for one load. Every PC-keyed Thumb hook must have its PCs marked here.
#define GS_THUMB_HOOK_MASK 0x7FFFu
// One bit per halfword (4KB, not 32KB: the Old 3DS has a 16KB data cache and
// no L2, and this is read on every Thumb step).
static uint32_t gsThumbHookPc[(GS_THUMB_HOOK_MASK + 1) / 32];
#define GS_THUMB_HOOK_AT(I) ((gsThumbHookPc[(I) >> 5] >> ((I) & 31)) & 1)
// Likewise one byte per opcode >> 6 for the opcode-keyed ones (memcpy loop
// 0x7820, particle loads 0x6980-0x69BF), so a step tests one OR of two.
static uint8_t gsThumbHookOp[0x400];
// The ARM loop's: ARM_PC >> 2 over IWRAM's 32KB, and a hash of the opcode.
// Every hook in the ARM loop's chain must be marked in one of them (or be a
// resume PC compared directly).
#define GS_ARM_HOOK_PC_MASK 0x1FFFu
#define GS_ARM_HOOK_OP_MASK 0xFFFu
static uint32_t gsArmHookPc[(GS_ARM_HOOK_PC_MASK + 1) / 32];
#define GS_ARM_HOOK_AT(I) ((gsArmHookPc[(I) >> 5] >> ((I) & 31)) & 1)
static uint32_t gsArmHookOp[(GS_ARM_HOOK_OP_MASK + 1) / 32];
#define GS_ARM_OP_HASH(OP) ((((OP) >> 16) ^ (OP)) & GS_ARM_HOOK_OP_MASK)
#define GS_ARM_OP_AT(H) ((gsArmHookOp[(H) >> 5] >> ((H) & 31)) & 1)
#define GS_ARM_OP_MARK(OP) (gsArmHookOp[GS_ARM_OP_HASH(OP) >> 5] |= 1u << (GS_ARM_OP_HASH(OP) & 31))
static bool gsThumbHookReady;

// Battle rewards (frontend config gsRewards): the battle reward tally adds
// each defeated enemy's coins and experience to running totals with
// `adds r3, r3, r2` then `str r3, [r7, #0 / #4]` (two coin stores, bonus and
// plain path, and one experience store; GSRecomp's notes, the same in Golden
// Sun, Reloaded, La Edad Perdida and Reloaded 2 at these addresses). At each
// str, r3 gets r2 more times the multiplier's extra, so the game's own totals
// and its "you got ..." messages show the multiplied amounts. ARM_PC of each
// str (instruction + 2); 0 when the game has none.
static uint32_t gsRewardPc[3];
bool gsGs2English = false; // The Lost Age in English (gba.c sets it at reset)
static int gsRewardHalves = 2; // the multiplier in halves: 2 = x1

void gsRewardSetHalves(int halves) {
	gsRewardHalves = halves >= 2 && halves <= 8 ? halves : 2;
}

static void _gsRewardScale(struct ARMCore* cpu) {
	uint16_t op = cpu->prefetch[0];
	if (op != 0x603B && op != 0x607B) {
		return; // not the tally's str r3, [r7, #0 / #4]
	}
	uint32_t added = (uint32_t) cpu->gprs[2];
	uint64_t extra = (uint64_t) added * (uint32_t) (gsRewardHalves - 2) / 2u;
	uint64_t total = (uint64_t) (uint32_t) cpu->gprs[3] + extra;
	cpu->gprs[3] = (int32_t) (uint32_t) (total > 0xFFFFFFFFull ? 0xFFFFFFFFull : total);
}

static void _gsArmHookMark(uint32_t first, uint32_t last) {
	uint32_t pc;
	for (pc = first; pc <= last; pc += WORD_SIZE_ARM) {
		uint32_t i = (pc >> 2) & GS_ARM_HOOK_PC_MASK;
		gsArmHookPc[i >> 5] |= 1u << (i & 31);
	}
}

static void _gsThumbHookMark(uint32_t first, uint32_t last) {
	uint32_t pc;
	for (pc = first; pc <= last; pc += WORD_SIZE_THUMB) {
		uint32_t i = (pc >> 1) & GS_THUMB_HOOK_MASK;
		gsThumbHookPc[i >> 5] |= 1u << (i & 31);
	}
}

static void _gsThumbHookSetup(void) {
	if (gsRomGame == GS_GAME_SPAIN) {
		_gsThumbHookMark(0x080D697Au, 0x080D697Au + 0x13Cu); // Nereida's loop (changed in Reloaded 1)
	}
	_gsThumbHookMark(GS_ROM(0x0800C132u), GS_ROM(0x0800C132u)); // battle slot scan
	_gsThumbHookMark(GS_ROM(0x0800BE98u), GS_ROM(0x0800BE98u)); // its other walks
	_gsThumbHookMark(GS_ROM(0x0800C2F2u), GS_ROM(0x0800C2F2u));
	_gsThumbHookMark(GS_ROM(0x0800CB60u), GS_ROM(0x0800CB60u));
	if (gsRomGame == GS_GAME_SPAIN) {
		// The actor update's common path (gs_particles.c gsTryActorJump), at
		// every instruction it runs (ARM_PC = instruction + 2).
		static const uint16_t actorRanges[][2] = {
			{ 0xC2F2, 0xC34E }, { 0xC350, 0xC37A }, { 0xC4FA, 0xC504 }, { 0xC610, 0xC634 },
			{ 0xC636, 0xC638 }, { 0xC664, 0xC674 }, { 0xC744, 0xC766 }, { 0xC78C, 0xC796 },
			{ 0xC7D8, 0xC7FA }, { 0xC81E, 0xC82E }, { 0xC87C, 0xC880 }, { 0xC8B2, 0xC8D8 },
			{ 0xC900, 0xC918 }, { 0xCEA6, 0xCEC0 }, { 0xCED2, 0xCED6 },
		};
		size_t a;
		for (a = 0; a < sizeof(actorRanges) / sizeof(*actorRanges); ++a) {
			_gsThumbHookMark(0x08000000u + actorRanges[a][0], 0x08000000u + actorRanges[a][1]);
		}
		// The world map's actor visibility pass (gs_particles.c gsTryVisJump):
		// EWRAM 0x020085F4-0x0200861E / 0x02008684-0x02008688, its thunks and
		// the ROM lookup 0x08090A24-0x08090A3A (ARM_PC = instruction + 2).
		_gsThumbHookMark(0x020085F6u, 0x02008620u);
		_gsThumbHookMark(0x02008686u, 0x0200868Au);
		_gsThumbHookMark(0x0200C466u, 0x0200C468u);
		_gsThumbHookMark(0x0808F402u, 0x0808F404u);
		_gsThumbHookMark(0x08090A26u, 0x08090A3Cu);
#ifdef GS_GEN_BATTLE
		GS_GEN_BATTLE_MARKS(); // the generated battle natives' block starts
		GS_GEN_BATTLE20_MARKS();
#endif
	}
	_gsThumbHookMark(GS_ROM(0x080C576Au), GS_ROM(0x080C576Au)); // palette scale
	_gsThumbHookMark(GS_ROM(0x080E710Au), GS_ROM(0x080E710Au)); // particle physics
	_gsThumbHookMark(GS_ROM(0x0800231Eu), GS_ROM(0x0800231Eu)); // cosine
	_gsThumbHookMark(GS_ROM(0x08002324u), GS_ROM(0x08002324u)); // sine
	_gsThumbHookMark(GS_ROM(0x080044BAu), GS_ROM(0x080044BAu)); // random
	_gsThumbHookMark(GS_ROM(0x080D172Au), GS_ROM(0x080D172Au)); // line loops
	_gsThumbHookMark(GS_ROM(0x080D17D0u), GS_ROM(0x080D17D0u));
	_gsThumbHookMark(GS_ROM(0x080209D0u), GS_ROM(0x080209D0u)); // nibble merge
	_gsThumbHookMark(GS_ROM(0x080209ACu), GS_ROM(0x080209ACu)); // its rows
	_gsThumbHookMark(GS_ROM(0x080209E8u), GS_ROM(0x080209E8u)); // a row's tail
	_gsThumbHookMark(GS_ROM(0x080E29A6u), GS_ROM(0x080E29A6u)); // dead particle loops
	_gsThumbHookMark(GS_ROM(0x080E2F7Au), GS_ROM(0x080E2F7Au));
	_gsThumbHookMark(GS_ROM(0x080E2FEAu), GS_ROM(0x080E2FEAu));
	_gsThumbHookMark(GS_ROM(0x080C4B5Au), GS_ROM(0x080C4B5Au) + 0x72u); // scanline fills
	_gsThumbHookMark(GS_ROM(0x08004496u), GS_ROM(0x08004496u)); // lookup
	_gsThumbHookMark(GS_ROM(0x08020D38u), GS_ROM(0x08020D38u)); // command icon
	_gsThumbHookMark(GS_ROM(0x0801CFDCu), GS_ROM(0x0801CFDCu) + 0x32u); // glyph loop
	_gsThumbHookMark(GS_ROM(0x0801D084u), GS_ROM(0x0801D084u)); // text packer
	_gsThumbHookMark(GS_ROM(0x0801E170u), GS_ROM(0x0801E170u)); // window recolouring
	// The battle reward tally's stores (gsRewardPc), in Spain's addresses.
	gsRewardPc[0] = GS_ROM(0x080C6610u);
	gsRewardPc[1] = GS_ROM(0x080C666Au);
	gsRewardPc[2] = GS_ROM(0x080C6676u);
	_gsThumbHookMark(gsRewardPc[0], gsRewardPc[0]);
	_gsThumbHookMark(gsRewardPc[1], gsRewardPc[1]);
	_gsThumbHookMark(gsRewardPc[2], gsRewardPc[2]);
	gsThumbHookOp[0x7820 >> 6] = 1;
	gsThumbHookOp[0x6980 >> 6] = 1;
	// The ARM loop's PC-keyed hooks (ARM_PC, one word ahead) ...
	_gsArmHookMark(0x03006108u + WORD_SIZE_ARM, 0x03006108u + WORD_SIZE_ARM); // decompressor
	_gsArmHookMark(0x03000B80u, 0x03000B80u + 0xFFu); // mixer output pass
	_gsArmHookMark(0x03000928u, 0x03000928u + 0x47u); // channel mixing loop, resumed inside
	_gsArmHookMark(0x03000CC0u, 0x03000CC0u + 0x133u); // synth loops
	_gsArmHookMark(0x03000400u, 0x03000400u + 0x1BFu); // division core
	_gsArmHookMark(0x03000254u, 0x03000254u + 0xFFu); // matrices
	_gsArmHookMark(0x03002494u, 0x03002494u + 0x77u); // sprite list scan
	_gsArmHookMark(0x03004304u, 0x03004304u + 0x77u); // its battle copy
	_gsArmHookMark(0x03000198u, 0x03000198u + 0x27u); // word fill
	_gsArmHookMark(0x030005E4u, 0x030005E4u + 0x6Bu); // byte decoder
	_gsArmHookMark(0x03002014u, 0x03002014u + 0x63u); // tile copy
	_gsArmHookMark(0x0300011Cu, 0x0300011Cu + 0xFu); // mul16
	_gsArmHookMark(0x0300644Cu, 0x0300644Cu + 0x4Bu); // sprite row blit
	_gsArmHookMark(0x03006454u, 0x03006454u + 0x6Fu); // its transparent variant
	_gsArmHookMark(0x03000728u, 0x03000728u); // gsEntryWatch
	// ... and opcode-keyed ones (prefetch[0]).
	static const uint32_t armOps[] = {
		0xE203C038u, 0xE92D4FE0u, 0xE4D15001u, 0xE4515001u, 0xE5998000u, // blend
		0xE8900078u, // fade
		0xE89000F0u, 0xE7514002u, 0xE25330DFu, // palette, back-copy, skip fill
		0xE0142003u, // byte-run decoder
		0xE890001Eu, 0xE0800002u, 0xE0090C97u, // mixer
		0xE8954403u, // The Lost Age's 8-sample mixing loop
		// The decompressors the game copies to its first free IWRAM (0x03002000
		// on area changes), The Lost Age's own code (gsTryGs2DecompJump).
		0xE1B020A2u, 0xE4D0E001u, 0xE1B0E08Eu,
		0xE3A0500Fu, 0xE0036005u, 0xE1B0C0ACu, // 4-bit move-to-front decoder
		0xE0D0C0B2u, 0xE4924004u, // room tile map builder
		0xE203C007u, // battle background decoder (gsTryGs2DeltaJump)
	};
	size_t i;
	for (i = 0; i < sizeof(armOps) / sizeof(*armOps); ++i) {
		GS_ARM_OP_MARK(armOps[i]);
	}
	gsThumbHookReady = true;
}
#endif

void ARMRunLoop(struct ARMCore* cpu) {
#ifdef GS_HOST_TIME
	uint64_t gsHtT0 = svcGetSystemTick();
#endif
#ifdef __3DS__
	if (UNLIKELY(!gsThumbHookReady)) {
		_gsThumbHookSetup();
	}
#endif
	if (cpu->executionMode == MODE_THUMB) {
#ifdef __3DS__
		// The Lost Age's battle effects (gs_fx.c), resumed after an event at
		// whatever instruction they stopped.
		if ((uint32_t) cpu->gprs[ARM_PC] - gsFxLo < gsFxHi - gsFxLo && cpu->cycles < cpu->nextEvent) {
			GS_HT_CALL(GS_HT_PART, gsTryFxJump);
		}
		while (cpu->cycles < cpu->nextEvent) {
			// gsInvestigateWatch's own address-range check (0x03007B60, see
			// video.c) was silently never firing for this hot spot --
			// ARMRunLoop's Thumb branch had zero diagnostic hooks at all,
			// unlike the ARM branch below, and it turns out the routine
			// there runs in Thumb mode (2026-10-18). Not calling the full
			// gsEntryWatch chain here (that one's ARM-mode-specific real-jump
			// redirect logic doesn't apply to Thumb execution) -- just the
			// cheap investigate-only probe.
#if defined(GS_DIAGNOSTICS) && defined(GS_MEMCPY_INVESTIGATION)
			// Per-Thumb-instruction probes from the (now-concluded, jump left
			// disabled) memcpy-loop investigation -- confirmed to make
			// GS_DIAGNOSTICS builds catastrophically slower (every single
			// Thumb step pays for both, regardless of relevance), which is
			// disqualifying overhead for anything else using GS_DIAGNOSTICS
			// (e.g. audio mixer shadow-validation work). Gated behind this
			// extra flag so a plain GS_DIAGNOSTICS build no longer pays this
			// cost; define GS_MEMCPY_INVESTIGATION too if revisiting that
			// specific investigation.
			gsInvestigateWatch(cpu);
			gsValidateMemcpyLoop(cpu);
#endif
			// Generic memcpy-loop real jump (see video.c's own comment) --
			// stays in Thumb mode throughout (no mode-switch break needed,
			// unlike the ARM-mode audio jumps below), so just let the loop
			// continue naturally into whatever's now at the redirected PC.
			// Called only on its loop head's opcode (ldrb r0, [r4]), its own
			// first check, so the other Thumb steps don't pay a call.
			// All the hooks only where gsThumbHookOp / gsThumbHookPc say one of
			// them may take this opcode / ARM_PC (one test for every other step).
			bool gsPcHook = GS_THUMB_HOOK_AT(((uint32_t) cpu->gprs[ARM_PC] >> 1) & GS_THUMB_HOOK_MASK);
#ifdef GS_EXP_BASE
			if (1) {
#else
			if (UNLIKELY(gsThumbHookOp[cpu->prefetch[0] >> 6] | gsPcHook)) {
#endif
			if (UNLIKELY(cpu->prefetch[0] == 0x7820) && gsTryMemcpyLoopJump(cpu)) {
				continue;
			}
			// Nereida's particle loop, live particles too (gs_particles.c):
			// taken from any PC of the loop (0x080D6978-0x080D6AB6, ARM_PC one
			// halfword ahead), so after an event it goes on where it stopped.
			if (UNLIKELY(gsPcHook) && (uint32_t) cpu->gprs[ARM_PC] - 0x080D697Au <= 0x13Cu && gsHleParticleEnabled &&
			    GS_HT_CALL(GS_HT_PART, gsTryNereidaJump)) {
				continue;
			}
			// Dead particles in battle-effect loops (gs_particles.c).
			if (UNLIKELY((cpu->prefetch[0] & 0xFFC0) == 0x6980) && GS_HT_CALL(GS_HT_PART, gsTryParticleJump)) {
				continue;
			}
			if (UNLIKELY(gsPcHook)) {
				// ... or started at a loop's head.
				if ((uint32_t) cpu->gprs[ARM_PC] - gsFxLo < gsFxHi - gsFxLo && GS_HT_CALL(GS_HT_PART, gsTryFxJump)) {
					continue;
				}
				// Battle rewards (gsRewardPc): scaled at the tally's stores, then
				// the str runs as usual.
				if (UNLIKELY(gsRewardHalves != 2) &&
				    ((uint32_t) cpu->gprs[ARM_PC] == gsRewardPc[0] || (uint32_t) cpu->gprs[ARM_PC] == gsRewardPc[1] ||
				     (uint32_t) cpu->gprs[ARM_PC] == gsRewardPc[2])) {
					_gsRewardScale(cpu);
				}
				// The battle slot scan at 0x0800C130 (gs_particles.c): empty slots.
				if ((uint32_t) cpu->gprs[ARM_PC] == GS_ROM(0x0800C132u) && GS_HT_CALL(GS_HT_PART, gsTrySlotScanJump)) {
					continue;
				}
				// Its upward walks at 0x0800BE96 / 0x0800C2F0 / 0x0800CB5E, at their heads.
				if (((uint32_t) cpu->gprs[ARM_PC] == GS_ROM(0x0800BE98u) || (uint32_t) cpu->gprs[ARM_PC] == GS_ROM(0x0800C2F2u) ||
				     (uint32_t) cpu->gprs[ARM_PC] == GS_ROM(0x0800CB60u)) &&
				    GS_HT_CALL(GS_HT_PART, gsTrySlotWalkJump)) {
					continue;
				}
				// The actor update's common path (0x0800C2F0-0x0800C916, its command
				// at 0x0800CEA4-0x0800CED4), anywhere in it.
				if ((uint32_t) cpu->gprs[ARM_PC] - 0x0800C2F2u <= 0xBE4u && GS_HT_CALL(GS_HT_PART, gsTryActorJump)) {
					continue;
				}
				// The world map's actor visibility pass (EWRAM overlay), its thunks
				// and lookup, anywhere in them.
				if (((uint32_t) cpu->gprs[ARM_PC] - 0x020085F6u <= 0x94u || (uint32_t) cpu->gprs[ARM_PC] - 0x0200C466u <= 2u ||
				     (uint32_t) cpu->gprs[ARM_PC] - 0x0808F402u <= 2u || (uint32_t) cpu->gprs[ARM_PC] - 0x08090A26u <= 0x16u) &&
				    GS_HT_CALL(GS_HT_PART, gsTryVisJump)) {
					continue;
				}
				// The battle flash palette scale at 0x080C5768, at its head.
				if ((uint32_t) cpu->gprs[ARM_PC] == GS_ROM(0x080C576Au) && GS_HT_CALL(GS_HT_PART, gsTryPalScaleJump)) {
					continue;
				}
				// Battle-effect functions and loops run whole (gs_particles.c): particle
				// physics, sine / cosine, random, line drawing.
				if ((uint32_t) cpu->gprs[ARM_PC] == GS_ROM(0x080E710Au) && GS_HT_CALL(GS_HT_PART, gsTryPhysJump)) {
					continue;
				}
				if (((uint32_t) cpu->gprs[ARM_PC] == GS_ROM(0x08002324u) || (uint32_t) cpu->gprs[ARM_PC] == GS_ROM(0x0800231Eu)) &&
				    GS_HT_CALL(GS_HT_PART, gsTrySinJump)) {
					continue;
				}
				if ((uint32_t) cpu->gprs[ARM_PC] == GS_ROM(0x080044BAu) && GS_HT_CALL(GS_HT_PART, gsTryRandJump)) {
					continue;
				}
				if (((uint32_t) cpu->gprs[ARM_PC] == GS_ROM(0x080D172Au) || (uint32_t) cpu->gprs[ARM_PC] == GS_ROM(0x080D17D0u)) &&
				    GS_HT_CALL(GS_HT_PART, gsTryLineJump)) {
					continue;
				}
				// The pixel-row merge's nibble loop at 0x080209CE (gs_particles.c), at its head.
				if ((uint32_t) cpu->gprs[ARM_PC] == GS_ROM(0x080209D0u) && GS_HT_CALL(GS_HT_PART, gsTryNibbleJump)) {
					continue;
				}
				// Its whole rows, from the outer loop's head 0x080209AA.
				if ((uint32_t) cpu->gprs[ARM_PC] == GS_ROM(0x080209ACu) && GS_HT_CALL(GS_HT_PART, gsTryNibbleRowJump)) {
					continue;
				}
				if ((uint32_t) cpu->gprs[ARM_PC] == GS_ROM(0x080209E8u) && GS_HT_CALL(GS_HT_PART, gsTryNibbleTailJump)) {
					continue;
				}
				// Three dead-particle loops at 0x080E29A4-0x080E2FE8 (heads checked there).
				if ((uint32_t) cpu->gprs[ARM_PC] - GS_ROM(0x080E29A6u) <= 0x644u && GS_HT_CALL(GS_HT_PART, gsTryDeadScanJump)) {
					continue;
				}
				// The scanline-table fills (heads 0x080C4B58-0x080C4BCA; gs_particles.c
				// takes only the four heads) and the lookup at 0x08004494.
				if ((uint32_t) cpu->gprs[ARM_PC] - GS_ROM(0x080C4B5Au) <= 0x72u && GS_HT_CALL(GS_HT_PART, gsTryFillJump)) {
					continue;
				}
				if ((uint32_t) cpu->gprs[ARM_PC] == GS_ROM(0x08004496u) && GS_HT_CALL(GS_HT_PART, gsTryFindJump)) {
					continue;
				}
				// The battle command icon's remap loop (gs_particles.c), at its head.
				if ((uint32_t) cpu->gprs[ARM_PC] == GS_ROM(0x08020D38u) && GS_HT_CALL(GS_HT_PART, gsTryIconJump)) {
					continue;
				}
				// The text renderer's glyph loop (gs_particles.c): row, pixel pair
				// and row end heads, ARM_PC 0x0801CFDC-0x0801D00E.
				if ((uint32_t) cpu->gprs[ARM_PC] - GS_ROM(0x0801CFDCu) <= 0x32u && GS_HT_CALL(GS_HT_PART, gsTryGlyphJump)) {
					continue;
				}
				// Its 8bpp-to-4bpp packer and the window recolouring's nibble loop
				// (gs_particles.c), at their heads.
				if ((uint32_t) cpu->gprs[ARM_PC] == GS_ROM(0x0801D084u) && GS_HT_CALL(GS_HT_PART, gsTryPackJump)) {
					continue;
				}
				if ((uint32_t) cpu->gprs[ARM_PC] == GS_ROM(0x0801E170u) && GS_HT_CALL(GS_HT_PART, gsTryRecolJump)) {
					continue;
				}
				// The generated natives (tools/gen_native.py), last: each
				// rejects the PCs it doesn't take with its own exact bitmap.
#ifdef GS_GEN_BATTLE
				GS_GEN_BATTLE_CALL()
				GS_GEN_BATTLE20_CALL()
#endif
				if (GS_HT_CALL(GS_HT_PART, gsTryGs2GenJump)) {
					continue;
				}
			}
			}
			// The Thumb recompiler (gs_jit.c), for cartridge code no hook takes.
			if (UNLIKELY(gsJitEnabled) && !gsPcHook && !gsThumbHookOp[cpu->prefetch[0] >> 6] && gsJitRun(cpu)) {
				continue;
			}
#if defined(GS_CODEPROF) || defined(GS_DIAGNOSTICS)
			if (gsCodeProfOn) {
				gsCodeProfStep(cpu);
			}
#endif
			GS_HT_STEP();
			ThumbStep(cpu);
		}
#else
		while (cpu->cycles < cpu->nextEvent) {
			ThumbStep(cpu);
		}
#endif
	} else {
#ifdef __3DS__
		while (cpu->cycles < cpu->nextEvent) {
#if !defined(GS_EXP_BASE2) && !defined(GS_DECOMP_SHADOW) && !defined(GS_DIAGNOSTICS)
			// Like the Thumb loop: the whole hook chain only where one of its
			// PC ranges, opcodes or the natives' resume PCs can match.
			{
				uint32_t gsPc = cpu->gprs[ARM_PC];
				uint32_t gsOp0 = cpu->prefetch[0];
				if (LIKELY(!(GS_ARM_HOOK_AT((gsPc >> 2) & GS_ARM_HOOK_PC_MASK) |
				             GS_ARM_OP_AT(GS_ARM_OP_HASH(gsOp0)) | (gsPc == gsBlendResumePc) |
				             (gsPc == gsRunResumePc + WORD_SIZE_ARM) | (gsPc == gsGs2Fmt2ResumePc)))) {
#ifdef GS_CODEPROF
					if (gsCodeProfOn) {
						gsCodeProfStep(cpu);
					}
#endif
					GS_HT_STEP();
					ARMStep(cpu);
					continue;
				}
			}
#endif
			// Golden Sun's battle graphics decompressor (gs_decomp.c): stays
			// in ARM mode, so just carry on from wherever it left the PC.
			// Called only at its loop head (GS_FMT2_LOOP, ARM_PC one word
			// ahead), its own first check; the shadow build watches more PCs.
#ifdef GS_DECOMP_SHADOW
			if (gsTryDecompJump(cpu)) {
#else
			if (UNLIKELY(cpu->gprs[ARM_PC] == 0x03006108 + WORD_SIZE_ARM) && gsTryDecompJump(cpu)) {
#endif
				continue;
			}
			// The Lost Age's decompressors for area changes, exact generated
			// natives (gs_decomp.c): its copy of this one and its format 0 / 1
			// one, which its overlays load at different addresses, at their loop
			// heads (by opcode: lsrs r2, r2, #1 / ldrb lr, [r0], #1 / lsls lr, lr,
			// #1) or where they stopped; also the menu's rotate / scale drawer.
			if (UNLIKELY(cpu->gprs[ARM_PC] == gsGs2Fmt2ResumePc || cpu->prefetch[0] == 0xE1B020A2u ||
			             cpu->prefetch[0] == 0xE4D0E001u || cpu->prefetch[0] == 0xE1B0E08Eu ||
			             cpu->prefetch[0] == 0xE1D060F4u || cpu->prefetch[0] == 0xE1A0AD28u ||
			             cpu->prefetch[0] == 0xE3A0500Fu || cpu->prefetch[0] == 0xE0036005u ||
			             cpu->prefetch[0] == 0xE1B0C0ACu || cpu->prefetch[0] == 0xE0D0C0B2u ||
			             cpu->prefetch[0] == 0xE4924004u) &&
			    gsTryGs2DecompJump(cpu)) {
				continue;
			}
			// Native loops, entered only on their first opcode so the other
			// steps pay a few compares rather than calls: battle effect
			// compositing (gs_blend.c), resident mixer output stage and
			// square root (gs_mixout.c). Both stop at a loop boundary in
			// ARM mode, exactly where the interpreter would be.
			{
				uint32_t gsOp = cpu->prefetch[0];
				// Blend entries as gsTryBlendJump takes them: where its last
				// run stopped for an event, a draw routine's push (with its
				// add r4, sp, #32), the row op, or a source ldrb / ldr r8 only
				// with the pairing next opcode.
				if (UNLIKELY((uint32_t) cpu->gprs[ARM_PC] == gsBlendResumePc || gsOp == 0xE203C038u ||
				             (gsOp == 0xE92D4FE0u && cpu->prefetch[1] == 0xE28D4020u) ||
				             ((gsOp == 0xE4D15001u || gsOp == 0xE4515001u) &&
				              (cpu->prefetch[1] == 0xE4998004u || cpu->prefetch[1] == 0xE4D98001u)) ||
				             (gsOp == 0xE5998000u && (cpu->prefetch[1] == 0xE4D15001u || cpu->prefetch[1] == 0xE4515001u))) &&
				    GS_HT_CALL(GS_HT_BLEND, gsTryBlendJump)) {
					continue;
				}
				if (UNLIKELY(gsOp == 0xE8900078u) && GS_HT_CALL(GS_HT_FADE, gsTryFadeJump)) {
					continue;
				}
				// Code found by its opcodes wherever it is (gs_mixout.c): the battle
				// palette brightening copied onto the stack, and the overlays' byte
				// back-copy, at their loop heads.
				if (UNLIKELY(gsOp == 0xE89000F0u && cpu->prefetch[1] == 0xE8A200F0u) &&
				    GS_HT_CALL(GS_HT_FADE, gsTryPalAddJump)) {
					continue;
				}
				if (UNLIKELY(gsOp == 0xE7514002u && cpu->prefetch[1] == 0xE4C14001u) &&
				    GS_HT_CALL(GS_HT_MIX, gsTryBackCopyJump)) {
					continue;
				}
				// The overlays' run-length fill with transparent skips, at its head.
				if (UNLIKELY(gsOp == 0xE25330DFu && cpu->prefetch[1] == 0x80811003u) &&
				    GS_HT_CALL(GS_HT_MIX, gsTrySkipFillJump)) {
					continue;
				}
				// Byte-run sprite decoder (gs_blend.c): a loop head, or where its
				// last run stopped for an event.
				if (UNLIKELY(gsOp == 0xE0142003u || (uint32_t) cpu->gprs[ARM_PC] == gsRunResumePc + WORD_SIZE_ARM) &&
				    GS_HT_CALL(GS_HT_BLEND, gsTryRunJump)) {
					continue;
				}
				// (The mixer output pass also anywhere inside it, 0x03000B7C-
				// 0x03000C78, and the channel mixing loop, 0x03000924-0x03000968:
				// they resume one instruction at a time after an event.)
				if (UNLIKELY(gsOp == 0xE890001Eu || gsOp == 0xE0800002u || gsOp == 0xE0090C97u ||
				             (uint32_t) cpu->gprs[ARM_PC] - 0x03000B80u < 0x100u ||
				             (uint32_t) cpu->gprs[ARM_PC] - 0x03000928u < 0x48u) &&
				    GS_HT_CALL(GS_HT_MIX, gsTryMixOutJump)) {
					continue;
				}
				// The Lost Age's 8-sample mixing loop, at a half's ldm or a sample's mulne (gs_mixout.c).
				if (UNLIKELY(gsOp == 0xE8954403u || gsOp == 0x10090C97u) && GS_HT_CALL(GS_HT_MIX, gsTryGs2Mix8Jump)) {
					continue;
				}
				// The Lost Age's plain triangles, at a row's head, and its textured ones,
				// also at any texel and a row's end (gs_mixout.c).
				if (UNLIKELY(gsOp == 0xE1B041C3u) && GS_HT_CALL(GS_HT_BLEND, gsTryGs2FlatJump)) {
					continue;
				}
				if (UNLIKELY((gsOp & 0xFFFFF01Fu) == 0xE00BA00Cu || gsOp == 0xE1B0A1C3u || gsOp == 0xE89D1D94u) && GS_HT_CALL(GS_HT_BLEND, gsTryGs2TriJump)) {
					continue;
				}
				// What comes before their rows, at one of its entries, and after them.
				if (UNLIKELY(gsOp == 0xE59D4018u || (gsOp & ~0xC0u) == 0xE3530000u || gsOp == 0xE8B00608u || gsOp == 0xE1B03846u ||
				             gsOp == 0xE92D0803u || gsOp == 0xE2090CFFu || gsOp == 0xE0730847u) &&
				    GS_HT_CALL(GS_HT_BLEND, gsTryGs2TriSetupJump)) {
					continue;
				}
				// Its effects' darkening trail, at a pass's start.
				if (UNLIKELY(gsOp == 0xE8900FF0u && cpu->prefetch[1] == 0xE8A20FF0u) && GS_HT_CALL(GS_HT_FADE, gsTryGs2DarkenJump)) {
					continue;
				}
				// The library's tile gatherer, at a tile's start.
				if (UNLIKELY(gsOp == 0xE8900030u && cpu->prefetch[1] == 0xE0800001u) && GS_HT_CALL(GS_HT_MIX, gsTryTileGatherJump)) {
					continue;
				}
				// The Lost Age's texture decoder, at any pixel.
				if (UNLIKELY(gsOp == 0xE203C007u && cpu->prefetch[1] == 0xE79FF10Cu) && GS_HT_CALL(GS_HT_MIX, gsTryGs2DeltaJump)) {
					continue;
				}
				// Its effects' canvas halving and its mixer's other loop, at a pass's head (gs_mixout.c).
				if (UNLIKELY(gsOp == 0xE89007F8u && cpu->prefetch[1] == 0xE8A107F8u) && GS_HT_CALL(GS_HT_FADE, gsTryGs2HalveJump)) {
					continue;
				}
				if (UNLIKELY(gsOp == 0xE8950283u) && GS_HT_CALL(GS_HT_MIX, gsTryGs2Mix4Jump)) {
					continue;
				}
				// The Lost Age's output pass, anywhere in it (gs_mixout.c).
				if (UNLIKELY((uint32_t) cpu->gprs[ARM_PC] - 0x03000DB4u < 0xB8u) &&
				    GS_HT_CALL(GS_HT_MIX, gsTryGs2OutJump)) {
					continue;
				}
				// The Lost Age's synthesized-wave loops, anywhere in them (gs_mixout.c).
				if (UNLIKELY((uint32_t) cpu->gprs[ARM_PC] - 0x03000F24u < 36 * 4u || (uint32_t) cpu->gprs[ARM_PC] - 0x03000FD4u < 28 * 4u ||
				             (uint32_t) cpu->gprs[ARM_PC] - 0x03001050u < 20 * 4u) &&
				    GS_HT_CALL(GS_HT_MIX, gsTryGs2SynthJump)) {
					continue;
				}
				// The mixer's synthesized-wave loops, anywhere in 0x03000CBC-0x03000DF0.
				if (UNLIKELY((uint32_t) cpu->gprs[ARM_PC] - 0x03000CC0u < 0x134u) && GS_HT_CALL(GS_HT_MIX, gsTrySynthJump)) {
					continue;
				}
				// The library's division core, anywhere in 0x030003FC-0x030005BB.
				if (UNLIKELY((uint32_t) cpu->gprs[ARM_PC] - 0x03000400u < 0x1C0u) && GS_HT_CALL(GS_HT_MIX, gsTryDivJump)) {
					continue;
				}
				// The library's matrix transforms, anywhere in 0x03000250-0x0300034F.
				if (UNLIKELY((uint32_t) cpu->gprs[ARM_PC] - 0x03000254u < 0x100u) && GS_HT_CALL(GS_HT_MIX, gsTryMatJump)) {
					continue;
				}
				// The sprite list build's bucket scan, anywhere in 0x03002490-0x03002507
				// or the battle overlay's copy at 0x03004300-0x03004377.
				if (UNLIKELY((uint32_t) cpu->gprs[ARM_PC] - 0x03002494u < 0x78u ||
				             (uint32_t) cpu->gprs[ARM_PC] - 0x03004304u < 0x78u) &&
				    GS_HT_CALL(GS_HT_MIX, gsTryOamScanJump)) {
					continue;
				}
				// The library's word fill loop, anywhere in 0x03000194-0x030001BB.
				if (UNLIKELY((uint32_t) cpu->gprs[ARM_PC] - 0x03000198u < 0x28u) && GS_HT_CALL(GS_HT_MIX, gsTryWordFillJump)) {
					continue;
				}
				// The library's byte decoder loop, anywhere in 0x030005E0-0x03000648.
				if (UNLIKELY((uint32_t) cpu->gprs[ARM_PC] - 0x030005E4u < 0x6Cu) && GS_HT_CALL(GS_HT_MIX, gsTryLzJump)) {
					continue;
				}
				// The overlay's tile copy, anywhere in 0x03002010-0x03002070.
				if (UNLIKELY((uint32_t) cpu->gprs[ARM_PC] - 0x03002014u < 0x64u) && GS_HT_CALL(GS_HT_MIX, gsTryTileCopyJump)) {
					continue;
				}
				// The library's 16.16 multiply, 0x03000118-0x03000124.
				if (UNLIKELY((uint32_t) cpu->gprs[ARM_PC] - 0x0300011Cu < 0x10u) && GS_HT_CALL(GS_HT_MIX, gsTryMul16Jump)) {
					continue;
				}
				// A battle overlay's sprite row blit, anywhere in 0x03006448-0x03006490.
				if (UNLIKELY((uint32_t) cpu->gprs[ARM_PC] - 0x0300644Cu < 0x4Cu) && GS_HT_CALL(GS_HT_MIX, gsTryRowCopyJump)) {
					continue;
				}
				// Its transparent variant, anywhere in 0x03006450-0x030064BC.
				if (UNLIKELY((uint32_t) cpu->gprs[ARM_PC] - 0x03006454u < 0x70u) && GS_HT_CALL(GS_HT_MIX, gsTryKeyCopyJump)) {
					continue;
				}
			}
			// Only the mixer entry (GS_ENTRY_WATCH_ADDR in video.c) does
			// anything there, unless diagnostics watch every step.
#ifndef GS_DIAGNOSTICS
			if (UNLIKELY(cpu->gprs[ARM_PC] == 0x03000728))
#endif
			gsEntryWatch(cpu);
			// gsEntryWatch can, when explicitly enabled (OFF by default --
			// see gsHleJumpEnabled in m4a_shadow.c), redirect execution to
			// Thumb mode mid-call (the Golden Sun audio-mixer HLE jump).
			// This loop body otherwise assumes ARM mode throughout (it's
			// only reached from the MODE_ARM branch above, checked once
			// per ARMRunLoop call, not per iteration) -- if the mode just
			// changed, stop immediately rather than calling ARMStep (an
			// ARM-mode step) against what's now a Thumb PC. Control
			// returns to ARMRunLoop's caller, which will re-enter and take
			// the MODE_THUMB branch correctly next time.
			if (cpu->executionMode == MODE_THUMB) {
				break;
			}
#ifdef GS_DIAGNOSTICS
			gsMultiWatch(cpu);
#endif
#if defined(GS_CODEPROF) || defined(GS_DIAGNOSTICS)
			if (gsCodeProfOn) {
				gsCodeProfStep(cpu);
			}
#endif
			GS_HT_STEP();
			ARMStep(cpu);
		}
#else
		while (cpu->cycles < cpu->nextEvent) {
			ARMStep(cpu);
		}
#endif
	}
#ifdef GS_HOST_TIME
	uint64_t gsHtT1 = svcGetSystemTick();
	cpu->irqh.processEvents(cpu);
	gsHtTicks[GS_HT_EV] += svcGetSystemTick() - gsHtT1;
	gsHtTicks[GS_HT_LOOP] += gsHtT1 - gsHtT0;
	++gsHtCalls[GS_HT_LOOP];
#else
	cpu->irqh.processEvents(cpu);
#endif
}

void ARMRunFake(struct ARMCore* cpu, uint32_t opcode) {
	if (cpu->executionMode == MODE_ARM) {
		cpu->gprs[ARM_PC] -= WORD_SIZE_ARM;
	} else {
		cpu->gprs[ARM_PC] -= WORD_SIZE_THUMB;
	}
	cpu->prefetch[1] = cpu->prefetch[0];
	cpu->prefetch[0] = opcode;
}

#ifdef __3DS__
// Called on every reset (gba.c): the Golden Sun hooks and natives only for
// its Spanish ROM. For any other game the tables stay empty, so the loops
// above never enter a hook. (At the end of the file so the PGO profile's
// source locations for the functions above don't move.)
void gsHooksSetGame(bool goldenSun, bool gs2) {
	extern void gsJitReset(void);
	gsJitReset();
#ifdef GS_PERF_LOG
	// Training mode (gs_hostprof.c): train.on read at each game load.
	extern bool gsTrainActive(void);
	gsTrainActive();
	extern void gsArmCheckRead(void);
	gsArmCheckRead();
#endif
	memset(gsThumbHookPc, 0, sizeof(gsThumbHookPc));
	memset(gsThumbHookOp, 0, sizeof(gsThumbHookOp));
	memset(gsArmHookPc, 0, sizeof(gsArmHookPc));
	memset(gsArmHookOp, 0, sizeof(gsArmHookOp));
	memset(gsRewardPc, 0, sizeof(gsRewardPc));
	if (goldenSun) {
		_gsThumbHookSetup();
	} else if (gs2) {
		// The Lost Age: its mixing loops (gs_mixout.c checks their code), by opcode.
		static const uint32_t gs2Ops[] = { 0xE8954403u, 0x10090C97u, 0xE0090C97u, 0xE08224AEu, 0xE022C082u, 0xE002C00Eu };
		size_t i;
		for (i = 0; i < sizeof(gs2Ops) / sizeof(*gs2Ops); ++i) {
			GS_ARM_OP_MARK(gs2Ops[i]);
		}
		// ... and its synthesized-wave loops by PC (ARM_PC, one word ahead).
		_gsArmHookMark(0x03000F24u, 0x03000F24u + 35 * 4u);
		_gsArmHookMark(0x03000FD4u, 0x03000FD4u + 27 * 4u);
		_gsArmHookMark(0x03001050u, 0x03001050u + 19 * 4u);
		// ... and its output pass, anywhere in it.
		_gsArmHookMark(0x03000DB4u, 0x03000DB4u + 45 * 4u);
		// Its integer square root's loop head (gsTryMixOutJump, as GS1's).
		_gsArmHookMark(0x030002ECu, 0x030002ECu);
		// Its decompressors' loop heads, by opcode (gsTryGs2DecompJump).
		GS_ARM_OP_MARK(0xE1B020A2u);
		GS_ARM_OP_MARK(0xE4D0E001u);
		GS_ARM_OP_MARK(0xE1B0E08Eu);
		// ... and its room tile map builder's (ldrh ip, [r0], #2 / ldr r4, [r2], #4).
		GS_ARM_OP_MARK(0xE0D0C0B2u);
		GS_ARM_OP_MARK(0xE4924004u);
		// ... and the menu's rotate / scale drawer's (ldrsh r6, [r0, #4] / lsr sl, r8, #26).
		GS_ARM_OP_MARK(0xE1D060F4u);
		GS_ARM_OP_MARK(0xE1A0AD28u);
		// ... and the menu's 4-bit move-to-front decoder's (mov r5, #15 / and r6, r3, r5 / lsrs ip, ip, #1).
		GS_ARM_OP_MARK(0xE3A0500Fu);
		GS_ARM_OP_MARK(0xE0036005u);
		GS_ARM_OP_MARK(0xE1B0C0ACu);
		// Its battle effects' compositing (gs_blend.c), Golden Sun's own code; the canvas
		// halving and the mixer's loop at 0x03000C78 (gs_mixout.c).
		static const uint32_t gs2Battle[] = { 0xE203C038u, 0xE92D4FE0u, 0xE4D15001u, 0xE4515001u, 0xE5998000u, 0xE8900078u,
			0xE89000F0u, 0xE7514002u, 0xE25330DFu, 0xE0142003u, 0xE89007F8u, 0xE8950283u,
			0xE1B0A1C3u, 0xE89D1D94u, 0xE1B041C3u,
			0xE59D4018u, 0xE3530080u, 0xE3530040u, 0xE8B00608u, 0xE1B03846u, 0xE92D0803u, 0xE2090CFFu, 0xE0730847u, 0xE8900030u, 0xE8900FF0u, 0xE203C007u };
		for (i = 0; i < sizeof(gs2Battle) / sizeof(*gs2Battle); ++i) {
			GS_ARM_OP_MARK(gs2Battle[i]);
		}
		// Its triangles' texel (and sl, fp, ip, the shift patched for the texture's width).
		GS_ARM_OP_MARK(0xE00BA00Cu);
		for (i = 1; i < 8; ++i) {
			GS_ARM_OP_MARK(0xE00BA02Cu | (uint32_t) i << 7);
		}
		// The generated native's block starts (gs_gen/gs2_hooks.inc; the
		// English ROM's own, gs2en_hooks.inc).
		if (gsGs2English) {
			GS_GEN_GS2EN_MARKS();
		} else {
			GS_GEN_GS2_MARKS();
		}
		gsFxMarks(_gsThumbHookMark);
		// The battle reward tally's stores (gsRewardPc), Spain and Reloaded 2;
		// 0x18 bytes before in the English one.
		uint32_t back = gsGs2English ? 0x18u : 0u;
		gsRewardPc[0] = 0x081283B8u - back;
		gsRewardPc[1] = 0x08128412u - back;
		gsRewardPc[2] = 0x0812841Eu - back;
		_gsThumbHookMark(gsRewardPc[0], gsRewardPc[0]);
		_gsThumbHookMark(gsRewardPc[1], gsRewardPc[1]);
		_gsThumbHookMark(gsRewardPc[2], gsRewardPc[2]);
	}
	gsThumbHookReady = true;
}
#endif

#ifdef __3DS__
// For the recompiler (gs_jit.c): whether a hook may take the Thumb step at
// this ARM_PC (instruction + 2) or opcode, so a block must stop before it.
bool gsThumbHooked(uint32_t armPc, uint16_t opcode) {
	return GS_THUMB_HOOK_AT((armPc >> 1) & GS_THUMB_HOOK_MASK) || gsThumbHookOp[opcode >> 6];
}
#endif

#ifdef GS_PERF_LOG
// One interpreter step, nothing else (gs_particles.c's lockstep check of the
// generated native, gencheck.on).
void gsThumbStep1(struct ARMCore* cpu) {
	ThumbStep(cpu);
}
#endif

#ifdef GS_PERF_LOG
// One ARM interpreter step (gs_decomp.c's lockstep check, armcheck.on).
void gsArmStep1(struct ARMCore* cpu) {
	ARMStep(cpu);
}
#endif
