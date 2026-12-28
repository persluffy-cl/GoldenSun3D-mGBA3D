/* The Lost Age's battle effects: every summon and Psynergy draws with loops
 * of its own in the cartridge's Thumb code (glow discs, wipes, pixel mixes),
 * thousands of instructions in the few frames that set an effect up. Run
 * here as generated natives, a basic block at a time and exactly as the
 * interpreter would leave things (tools/gs3d/gen_fx.py, which says how).
 */
#include <mgba-util/common.h>

#ifdef __3DS__
#include <mgba/internal/arm/arm.h>
#include <mgba/internal/arm/isa-inlines.h>
#include <mgba/internal/gba/gba.h>

#include "gs_sig.h"

#include <string.h>

extern bool gsHleParticleEnabled;
extern bool gsPlainBranches(struct ARMCore* cpu);

// (Flag sources nobody reads.)
#pragma GCC diagnostic ignored "-Wunused-variable"
#include "gs_gen/gs2_fx.inc"

#define GS_FX_UNITS FX_N(_fxUnits)
static struct {
	uint32_t base, end;
	bool (*run)(struct ARMCore* cpu, uint32_t base);
} gsFx[GS_FX_UNITS];
static int gsFxCount;
uint32_t gsFxLo = 0, gsFxHi = 0; // every unit is in [gsFxLo, gsFxHi)

unsigned gsFxEntries, gsFxCycles;

// On every reset, before the hooks are marked (gba.c): each unit where this
// ROM has it, by signature. `game`: The Lost Age.
void gsFxSetGame(struct GBA* gba, bool game) {
	gsFxCount = 0;
	gsFxLo = gsFxHi = 0;
	if (!game) {
		return;
	}
	const uint8_t* rom = (const uint8_t*) gba->memory.rom;
	size_t u;
	for (u = 0; u < GS_FX_UNITS; ++u) {
		const struct GsFxUnit* f = &_fxUnits[u];
		int b;
		for (b = 0; b < f->bases; ++b) {
			uint32_t base = f->base[b];
			if ((base & 0x1FFFFFF) + f->size + 0x400 > gba->memory.romSize) {
				continue;
			}
			uint32_t h = GS_SIG_SEED;
			int r, i;
			for (r = 0; r < f->ranges; ++r) {
				const uint16_t* q = (const uint16_t*) &rom[(base & 0x1FFFFFF) + f->range[r][0]];
				for (i = 0; i < f->range[r][1]; ++i) {
					h = gsSigStep(h, q[i]);
				}
			}
			if (h != f->sig) {
				continue;
			}
			// (Units are in address order; so are their copies in one ROM.)
			int k = gsFxCount++;
			while (k > 0 && gsFx[k - 1].base > base) {
				gsFx[k] = gsFx[k - 1];
				--k;
			}
			gsFx[k].base = base;
			gsFx[k].end = base + f->size;
			gsFx[k].run = f->run;
			break;
		}
	}
	if (gsFxCount) {
		gsFxLo = gsFx[0].base;
		gsFxHi = gsFx[gsFxCount - 1].end;
	}
}

// The interpreter's entries: loop heads, and where a unit goes on after an
// instruction of the interpreter's (as ARM_PC, an instruction ahead).
void gsFxMarks(void (*mark)(uint32_t first, uint32_t last)) {
	int k;
	size_t u;
	for (k = 0; k < gsFxCount; ++k) {
		for (u = 0; u < GS_FX_UNITS; ++u) {
			if (_fxUnits[u].run == gsFx[k].run) {
				int i;
				for (i = 0; i < _fxUnits[u].marks; ++i) {
					uint32_t pc = gsFx[k].base + _fxUnits[u].mark[i] + WORD_SIZE_THUMB;
					mark(pc, pc);
				}
			}
		}
	}
}

// The timing the blocks were made for: The Lost Age's WAITCNT (0x4017).
static bool _fxUsable(struct ARMCore* cpu) {
	const struct GBA* gba = (const struct GBA*) cpu->master;
	const struct GBAMemory* m = &gba->memory;
	return gsHleParticleEnabled && cpu->memory.load32 == GBALoad32 && cpu->memory.store32 == GBAStore32 &&
	    cpu->memory.load16 == GBALoad16 && cpu->memory.store16 == GBAStore16 && cpu->memory.load8 == GBALoad8 &&
	    cpu->memory.store8 == GBAStore8 && (m->activeRegion & ~1) == GBA_REGION_ROM0 && m->prefetch &&
	    cpu->memory.activeSeqCycles16 == FX_S16 && cpu->memory.activeNonseqCycles16 == FX_N16 &&
	    m->waitstatesNonseq16[GBA_REGION_EWRAM] == 2 && m->waitstatesNonseq32[GBA_REGION_EWRAM] == 5 && gsPlainBranches(cpu);
}

#ifdef GS_PERF_LOG
extern uint32_t gsNatMask;
#endif

// At a Thumb PC in [gsFxLo, gsFxHi) (arm.c): runs its unit up to the next
// event or the interpreter's next instruction; false, nothing done, if it
// can't take the one at hand.
__attribute__((noinline)) bool gsTryFxJump(struct ARMCore* cpu) {
	uint32_t pc = (uint32_t) cpu->gprs[ARM_PC] - WORD_SIZE_THUMB;
	int lo = 0, hi = gsFxCount;
	while (lo < hi) {
		int mid = (lo + hi) >> 1;
		if (pc >= gsFx[mid].end) {
			lo = mid + 1;
		} else {
			hi = mid;
		}
	}
	if (lo == gsFxCount || pc < gsFx[lo].base || !_fxUsable(cpu)) {
		return false;
	}
#ifdef GS_PERF_LOG
	if (!((gsNatMask >> 29) & 1)) {
		return false;
	}
	int32_t before = cpu->cycles;
	bool ran = gsFx[lo].run(cpu, gsFx[lo].base);
	gsFxEntries += ran;
	gsFxCycles += cpu->cycles - before;
	return ran;
#else
	return gsFx[lo].run(cpu, gsFx[lo].base);
#endif
}
#endif
