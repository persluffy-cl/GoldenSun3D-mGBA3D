/* Exact interpreted-instruction profile for a determinism check (perf
 * builds, only with sdmc:/3ds/mgba/codeprof.on; meant for Azahar, it slows
 * every step). Counts every instruction the interpreter executes per
 * (address, opcode), so overlays swapped in at the same address stay apart,
 * and copies 1KB of IWRAM around hot ARM code while it is running (the
 * overlays are gone by the end of the frame). Native paths (audio HLE,
 * decompressor, gs_blend.c) aren't counted: this is what is left.
 * Written at the end of the check: codeprof.log, codeprof.bin.
 */
#include <mgba/internal/arm/arm.h>
#include <mgba/internal/gba/gba.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(GS_PERF_LOG) || defined(GS_DIAGNOSTICS)
#define GS_CP_SLOTS 65536
#define GS_CP_WINDOWS 128
#define GS_CP_WINDOW_SIZE 1024
#define GS_CP_WINDOW_AFTER 2000

bool gsCodeProfOn = false;

struct GsCpEntry {
	uint32_t pc; // bit 0 set for Thumb
	uint32_t op;
	uint32_t count;
};
static struct GsCpEntry* gsCp;
static uint32_t gsCpTotal;
static uint32_t gsCpDropped;
static uint32_t gsCpWindowBase[GS_CP_WINDOWS];
static uint8_t (*gsCpWindow)[GS_CP_WINDOW_SIZE];
static int gsCpWindows;

// Segment of the check the current frame belongs to (see gsCodeProfFrame),
// and interpreted instructions per check frame.
#define GS_CP_SEGMENTS 1024
#define GS_CP_FRAMES (60 * 60 * 15)
static uint32_t gsCpSeg;
static uint32_t gsCpFrame;
static uint32_t* gsCpPerFrame;
static uint16_t* gsCpFrameSeg;

// Interpreted instructions per (64-byte code block, segment), to see which
// routines a stretch of the check (a summon, a Psynergy) spends its time in.
#define GS_CP_BLOCK_SLOTS 524288
struct GsCpBlock {
	uint32_t block; // bit 0 set for Thumb
	uint32_t seg;
	uint32_t count;
};
static struct GsCpBlock* gsCpBlocks;

// Spike frames: the current frame's blocks (cleared each frame); a frame
// over GS_CP_SPIKE interpreted instructions gets its hottest blocks written
// to codeprof_spk.log.
#define GS_CP_FRAME_SLOTS 4096
#define GS_CP_SPIKE 25000
#define GS_CP_SPIKE_LOG (512 * 1024)
static struct GsCpBlock* gsCpFrameBlocks;
static char* gsCpSpikeLog;
static size_t gsCpSpikeLen;

static void _start(const char* flag);

void gsCodeProfStart(void) {
	_start("sdmc:/3ds/mgba/codeprof.on");
}

// Battles instead of determinism checks (sdmc:/3ds/mgba/codeprof_bt.on):
// from a battle's first frame to its report (gui-runner.c), segments by
// battle phase (gsCodeProfBattleFrame).
static bool gsCpBattle = false;

void gsCodeProfBattleStart(void) {
	FILE* on = fopen("sdmc:/3ds/mgba/codeprof_bt.on", "r");
	if (!on) {
		return;
	}
	fclose(on);
	_start("sdmc:/3ds/mgba/codeprof_bt.on");
	gsCpBattle = gsCodeProfOn;
}

// The battle's report is out: its profile too (as codeprof.log & co.).
void gsCodeProfBattleEnd(void) {
	extern void gsCodeProfDump(void);
	if (gsCpBattle) {
		gsCpBattle = false;
		gsCodeProfDump();
	}
}

static void _start(const char* flag) {
	FILE* on = fopen(flag, "r");
	gsCodeProfOn = on != NULL;
	if (!on) {
		return;
	}
	fclose(on);
	if (!gsCp) {
		gsCp = calloc(GS_CP_SLOTS, sizeof(*gsCp));
		gsCpWindow = calloc(GS_CP_WINDOWS, GS_CP_WINDOW_SIZE);
		gsCpBlocks = calloc(GS_CP_BLOCK_SLOTS, sizeof(*gsCpBlocks));
		gsCpPerFrame = calloc(GS_CP_FRAMES, sizeof(*gsCpPerFrame));
		gsCpFrameSeg = calloc(GS_CP_FRAMES, sizeof(*gsCpFrameSeg));
		gsCpFrameBlocks = calloc(GS_CP_FRAME_SLOTS, sizeof(*gsCpFrameBlocks));
		gsCpSpikeLog = malloc(GS_CP_SPIKE_LOG);
		if (!gsCp || !gsCpWindow || !gsCpBlocks || !gsCpPerFrame || !gsCpFrameSeg || !gsCpFrameBlocks || !gsCpSpikeLog) {
			gsCodeProfOn = false;
			return;
		}
	}
	memset(gsCp, 0, GS_CP_SLOTS * sizeof(*gsCp));
	memset(gsCpBlocks, 0, GS_CP_BLOCK_SLOTS * sizeof(*gsCpBlocks));
	memset(gsCpPerFrame, 0, GS_CP_FRAMES * sizeof(*gsCpPerFrame));
	memset(gsCpFrameSeg, 0, GS_CP_FRAMES * sizeof(*gsCpFrameSeg));
	memset(gsCpFrameBlocks, 0, GS_CP_FRAME_SLOTS * sizeof(*gsCpFrameBlocks));
	gsCpSpikeLen = 0;
	gsCpSeg = 0;
	gsCpFrame = 0;
	gsCpTotal = 0;
	gsCpDropped = 0;
	gsCpWindows = 0;
}

static void _window(struct GBA* gba, uint32_t pc, uint32_t op) {
	int w;
	for (w = 0; w < gsCpWindows; ++w) {
		uint32_t off = pc - gsCpWindowBase[w];
		if (off < GS_CP_WINDOW_SIZE && memcmp(&gsCpWindow[w][off], &op, 4) == 0) {
			return;
		}
	}
	if (gsCpWindows == GS_CP_WINDOWS) {
		return;
	}
	uint32_t base = (pc & ~511u) - 256;
	if (base < 0x03000000) {
		base = 0x03000000;
	}
	if (base > 0x03008000 - GS_CP_WINDOW_SIZE) {
		base = 0x03008000 - GS_CP_WINDOW_SIZE;
	}
	gsCpWindowBase[gsCpWindows] = base;
	memcpy(gsCpWindow[gsCpWindows], (const uint8_t*) gba->memory.iwram + (base & 0x7FFF), GS_CP_WINDOW_SIZE);
	++gsCpWindows;
}

void gsCodeProfStep(struct ARMCore* cpu) {
	bool thumb = cpu->executionMode == MODE_THUMB;
	uint32_t pc = cpu->gprs[ARM_PC] - (thumb ? 2 : 4);
	uint32_t key = pc | thumb;
	uint32_t op = cpu->prefetch[0];
	++gsCpTotal;
	if (gsCpFrame < GS_CP_FRAMES) {
		++gsCpPerFrame[gsCpFrame];
	}
	uint32_t block = (pc & ~63u) | thumb;
	uint32_t h = ((block ^ (gsCpSeg * 0x9E3779B1u)) * 2654435761u) >> 13;
	int p;
	for (p = 0; p < 64; ++p) {
		struct GsCpBlock* b = &gsCpBlocks[(h + p) & (GS_CP_BLOCK_SLOTS - 1)];
		if (!b->count) {
			b->block = block;
			b->seg = gsCpSeg;
			b->count = 1;
			break;
		}
		if (b->block == block && b->seg == gsCpSeg) {
			++b->count;
			break;
		}
	}
	h = (block * 2654435761u) >> 20;
	for (p = 0; p < 64; ++p) {
		struct GsCpBlock* b = &gsCpFrameBlocks[(h + p) & (GS_CP_FRAME_SLOTS - 1)];
		if (!b->count || b->block == block) {
			b->block = block;
			++b->count;
			break;
		}
	}
	h = ((key ^ (op * 0x9E3779B1u)) * 2654435761u) >> 16;
	for (p = 0; p < 64; ++p) {
		struct GsCpEntry* e = &gsCp[(h + p) & (GS_CP_SLOTS - 1)];
		if (!e->count) {
			e->pc = key;
			e->op = op;
			e->count = 1;
			return;
		}
		if (e->pc == key && e->op == op) {
			++e->count;
			if (e->count == GS_CP_WINDOW_AFTER && !thumb && (pc >> 24) == 0x03) {
				_window((struct GBA*) cpu->master, pc, op);
			}
			return;
		}
	}
	++gsCpDropped;
}

// Called once per check frame: frame is the check frame that just ended,
// battleT the frames since the scripted battle began (-1 outside battles).
// Segment 0 is the map, 1 + battleT / 60 one second of battle each.
static int _blockByCount(const void* a, const void* b) {
	uint32_t ca = ((const struct GsCpBlock*) a)->count;
	uint32_t cb = ((const struct GsCpBlock*) b)->count;
	return ca < cb ? 1 : ca > cb ? -1 : 0;
}

static void _spikeFrame(int frame, uint32_t count) {
	if (count > GS_CP_SPIKE && gsCpSpikeLen + 1024 < GS_CP_SPIKE_LOG) {
		qsort(gsCpFrameBlocks, GS_CP_FRAME_SLOTS, sizeof(*gsCpFrameBlocks), _blockByCount);
		gsCpSpikeLen += sprintf(gsCpSpikeLog + gsCpSpikeLen, "F %d %u\n", frame, count);
		int i;
		for (i = 0; i < 24 && gsCpFrameBlocks[i].count; ++i) {
			gsCpSpikeLen += sprintf(gsCpSpikeLog + gsCpSpikeLen, "  %08X%c %u\n", gsCpFrameBlocks[i].block & ~1u,
			                        (gsCpFrameBlocks[i].block & 1) ? 't' : 'a', gsCpFrameBlocks[i].count);
		}
	}
	memset(gsCpFrameBlocks, 0, GS_CP_FRAME_SLOTS * sizeof(*gsCpFrameBlocks));
}

void gsCodeProfFrame(int frame, int battleT) {
	if (frame >= 0 && frame < GS_CP_FRAMES) {
		gsCpFrameSeg[frame] = gsCpSeg;
		_spikeFrame(frame, gsCpPerFrame[frame]);
	}
	gsCpFrame = frame + 1;
	if (battleT < 0) {
		gsCpSeg = 0;
	} else {
		gsCpSeg = 1 + battleT / 60;
		if (gsCpSeg >= GS_CP_SEGMENTS) {
			gsCpSeg = GS_CP_SEGMENTS - 1;
		}
	}
}

// A battle frame just ended: segment 1 + the battle phase (0x02030003:
// 0 start, 1 actions, 2 commands) for the next one.
void gsCodeProfBattleFrame(int frame, int phase) {
	if (!gsCpBattle) {
		return;
	}
	if (frame >= 0 && frame < GS_CP_FRAMES) {
		gsCpFrameSeg[frame] = gsCpSeg;
	}
	gsCpFrame = frame + 1;
	gsCpSeg = 1 + (phase & 15);
}

static int _blockBySegCount(const void* a, const void* b) {
	const struct GsCpBlock* x = a;
	const struct GsCpBlock* y = b;
	if (x->seg != y->seg) {
		return x->seg < y->seg ? -1 : 1;
	}
	return x->count < y->count ? 1 : x->count > y->count ? -1 : 0;
}

static int _byCount(const void* a, const void* b) {
	uint32_t ca = ((const struct GsCpEntry*) a)->count;
	uint32_t cb = ((const struct GsCpEntry*) b)->count;
	return ca < cb ? 1 : ca > cb ? -1 : 0;
}

void gsCodeProfDump(void) {
	if (!gsCodeProfOn) {
		return;
	}
	gsCodeProfOn = false;
	FILE* f = fopen("sdmc:/3ds/mgba/codeprof.log", "w");
	if (f) {
		// Totals per area: ARM/Thumb x BIOS, EWRAM, IWRAM, ROM, other.
		uint32_t area[2][5] = { { 0 } };
		uint32_t i;
		for (i = 0; i < GS_CP_SLOTS; ++i) {
			if (gsCp[i].count) {
				uint32_t r = (gsCp[i].pc >> 24);
				int a = r == 0 ? 0 : r == 2 ? 1 : r == 3 ? 2 : r >= 8 ? 3 : 4;
				area[gsCp[i].pc & 1][a] += gsCp[i].count;
			}
		}
		fprintf(f, "# instructions=%u dropped=%u windows=%d\n", gsCpTotal, gsCpDropped, gsCpWindows);
		fprintf(f, "# arm   bios=%u ewram=%u iwram=%u rom=%u other=%u\n", area[0][0], area[0][1], area[0][2], area[0][3], area[0][4]);
		fprintf(f, "# thumb bios=%u ewram=%u iwram=%u rom=%u other=%u\n", area[1][0], area[1][1], area[1][2], area[1][3], area[1][4]);
		qsort(gsCp, GS_CP_SLOTS, sizeof(*gsCp), _byCount);
		for (i = 0; i < 4000 && gsCp[i].count; ++i) {
			fprintf(f, "%08X%c %08X %u\n", gsCp[i].pc & ~1u, (gsCp[i].pc & 1) ? 't' : 'a', gsCp[i].op, gsCp[i].count);
		}
		fclose(f);
	}
	f = fopen("sdmc:/3ds/mgba/codeprof_seg.log", "w");
	if (f) {
		// Per frame: check frame, segment, interpreted instructions.
		uint32_t i;
		for (i = 0; i < gsCpFrame && i < GS_CP_FRAMES; ++i) {
			fprintf(f, "f %u %u %u\n", i, gsCpFrameSeg[i], gsCpPerFrame[i]);
		}
		// Per segment: total, then its 20 hottest 64-byte blocks.
		qsort(gsCpBlocks, GS_CP_BLOCK_SLOTS, sizeof(*gsCpBlocks), _blockBySegCount);
		uint32_t seg = ~0u;
		int shown = 0;
		for (i = 0; i < GS_CP_BLOCK_SLOTS; ++i) {
			const struct GsCpBlock* b = &gsCpBlocks[i];
			if (!b->count) {
				continue;
			}
			if (b->seg != seg) {
				seg = b->seg;
				shown = 0;
				uint32_t total = 0;
				uint32_t j;
				for (j = i; j < GS_CP_BLOCK_SLOTS && gsCpBlocks[j].seg == seg; ++j) {
					total += gsCpBlocks[j].count;
				}
				fprintf(f, "seg %u total=%u\n", seg, total);
			}
			if (shown < 20) {
				fprintf(f, "  %08X%c %u\n", b->block & ~1u, (b->block & 1) ? 't' : 'a', b->count);
				++shown;
			}
		}
		fclose(f);
	}
	f = fopen("sdmc:/3ds/mgba/codeprof_spk.log", "w");
	if (f) {
		fwrite(gsCpSpikeLog, 1, gsCpSpikeLen, f);
		fclose(f);
	}
	f = fopen("sdmc:/3ds/mgba/codeprof.bin", "wb");
	if (f) {
		int w;
		for (w = 0; w < gsCpWindows; ++w) {
			fwrite(&gsCpWindowBase[w], 4, 1, f);
			fwrite(gsCpWindow[w], 1, GS_CP_WINDOW_SIZE, f);
		}
		fclose(f);
	}
}
#endif
