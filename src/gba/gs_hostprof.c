/* Host-time profile of a determinism check (perf builds, only with
 * sdmc:/3ds/mgba/hostprof.on): a thread above the emulation wakes every
 * ~1 ms and notes what the emulation thread is doing at that moment,
 * from tags it keeps up to date at no real cost:
 *   - outside runFrame (frontend: 3D conversion, upload, vsync wait...),
 *   - inside a timing event (by event name: video, DMA, timers, audio...),
 *   - otherwise the CPU: the guest PC, which a native leaves at its entry
 *     PC while it runs, so natives show up at their hook address.
 * Unlike the PC sampler in video.c (per scanline, emulated time) this is
 * where the console's time goes. Written at the end of the check:
 * hostprof.log.
 */
#include <mgba/internal/arm/arm.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__3DS__) && defined(GS_PERF_LOG)
#include <3ds.h>
#include <mgba/internal/gba/gba.h>

volatile const char* gsHostEvent = NULL;
volatile int gsHostFront = 1;
// The determinism check's phase of this frame (0 map, 1 battle, -1 none) and
// the one hostprof.on asks for ("m" / "b"; -2 all).
volatile int gsHostPhase = -1;
static int gsHpWant = -2;
// hostprof.on "r FIRST END": only the check's frames FIRST <= frame < END.
static int gsHpLo = -1, gsHpHi = -1;
extern int gsDeterminismFrameIndex(void);

static struct ARMCore* volatile gsHpCpu;
static volatile bool gsHpActive;
static volatile bool gsHpRun;
static Thread gsHpThread;
static uint64_t gsHpStartTick;

#define GS_HP_EVENTS 24
static const char* gsHpEvName[GS_HP_EVENTS];
static uint32_t gsHpEvCount[GS_HP_EVENTS];
static uint32_t gsHpEvOther;
static uint32_t gsHpFrontCount;
static uint32_t gsHpCpuCount;
static uint32_t gsHpTotal;

#define GS_HP_SLOTS 16384
#define GS_HP_SLOT_SHIFT 18 // 32 - log2(GS_HP_SLOTS)
#define GS_HP_PROBE 32
static uint32_t gsHpKey[GS_HP_SLOTS];
static uint32_t gsHpCount[GS_HP_SLOTS];
static uint32_t gsHpDropped;

static bool gsTrOn;
static void _gsTrSample(void);

static void _gsHpSample(void) {
	if (gsTrOn) {
		_gsTrSample();
		return;
	}
	if (gsHpWant != -2 && gsHostPhase != gsHpWant) {
		return;
	}
	if (gsHpLo >= 0) {
		int frame = gsDeterminismFrameIndex();
		if (frame < gsHpLo || frame >= gsHpHi) {
			return;
		}
	}
	++gsHpTotal;
	if (gsHostFront) {
		++gsHpFrontCount;
		return;
	}
	const char* ev = (const char*) gsHostEvent;
	if (ev) {
		int i;
		for (i = 0; i < GS_HP_EVENTS; ++i) {
			if (gsHpEvName[i] == ev) {
				++gsHpEvCount[i];
				return;
			}
			if (!gsHpEvName[i]) {
				gsHpEvName[i] = ev;
				gsHpEvCount[i] = 1;
				return;
			}
		}
		++gsHpEvOther;
		return;
	}
	struct ARMCore* cpu = gsHpCpu;
	if (!cpu) {
		return;
	}
	++gsHpCpuCount;
	bool thumb = cpu->executionMode == MODE_THUMB;
	// The PC runs one instruction ahead (prefetch).
	uint32_t key = ((uint32_t) (cpu->gprs[ARM_PC] - (thumb ? WORD_SIZE_THUMB : WORD_SIZE_ARM)) & ~1u) | (thumb ? 1u : 0u);
	uint32_t slot = (key * 2654435761u) >> GS_HP_SLOT_SHIFT;
	int p;
	for (p = 0; p < GS_HP_PROBE; ++p) {
		uint32_t s = (slot + p) & (GS_HP_SLOTS - 1);
		if (!gsHpCount[s]) {
			gsHpKey[s] = key;
			gsHpCount[s] = 1;
			return;
		}
		if (gsHpKey[s] == key) {
			++gsHpCount[s];
			return;
		}
	}
	++gsHpDropped;
}

static void _gsHpThread(void* arg) {
	UNUSED(arg);
	while (gsHpRun) {
		// 1 ms: a few us of switching per sample, ~1% of the emulation.
		svcSleepThread(1000000);
		if (gsHpActive) {
			_gsHpSample();
		}
	}
}

void gsHostProfStart(struct ARMCore* cpu) {
	FILE* on = fopen("sdmc:/3ds/mgba/hostprof.on", "r");
	if (!on) {
		return;
	}
	int c = fgetc(on);
	gsHpWant = c == 'm' ? 0 : c == 'b' ? 1 : -2;
	gsHpLo = gsHpHi = -1;
	if (c == 'r' && fscanf(on, "%d %d", &gsHpLo, &gsHpHi) != 2) {
		gsHpLo = gsHpHi = -1;
	}
	fclose(on);
	gsHpActive = false;
	gsHpCpu = cpu;
	memset(gsHpEvName, 0, sizeof(gsHpEvName));
	memset(gsHpEvCount, 0, sizeof(gsHpEvCount));
	memset(gsHpKey, 0, sizeof(gsHpKey));
	memset(gsHpCount, 0, sizeof(gsHpCount));
	gsHpEvOther = gsHpFrontCount = gsHpCpuCount = gsHpTotal = gsHpDropped = 0;
	if (!gsHpThread) {
		gsHpRun = true;
		// Core 0, the emulation's own, above it: each sample interrupts the
		// emulation briefly, like a timer interrupt would. On core 1 it took
		// time from the Old 3DS's render thread there, and the frame doubled
		// (2026-11-17: 245 s check, "frontend" 70% waiting on that thread).
		gsHpThread = threadCreate(_gsHpThread, NULL, 0x1000, 0x18, 0, false);
		if (!gsHpThread) {
			gsHpThread = threadCreate(_gsHpThread, NULL, 0x1000, 0x18, -2, false);
		}
	}
	gsHpStartTick = svcGetSystemTick();
	gsHpActive = gsHpThread != NULL;
}

static int _gsHpCmp(const void* a, const void* b) {
	uint32_t x = ((const uint32_t*) a)[1];
	uint32_t y = ((const uint32_t*) b)[1];
	return x < y ? 1 : x > y ? -1 : 0;
}

void gsHostProfStop(void) {
	if (!gsHpActive) {
		return;
	}
	gsHpActive = false;
	svcSleepThread(1000000);
	double ms = (double) (svcGetSystemTick() - gsHpStartTick) / (SYSCLOCK_ARM11 / 1000.0);
	FILE* f = fopen("sdmc:/3ds/mgba/hostprof.log", "w");
	if (!f) {
		return;
	}
	double total = gsHpTotal ? gsHpTotal : 1;
	fprintf(f, "# samples=%lu over %.0f ms (%.1f us apart) dropped=%lu\n", (unsigned long) gsHpTotal, ms,
	        gsHpTotal ? ms * 1000.0 / gsHpTotal : 0.0, (unsigned long) gsHpDropped);
	fprintf(f, "frontend %.2f%%\n", 100.0 * gsHpFrontCount / total);
	fprintf(f, "cpu      %.2f%%\n", 100.0 * gsHpCpuCount / total);
	int i;
	for (i = 0; i < GS_HP_EVENTS && gsHpEvName[i]; ++i) {
		fprintf(f, "event    %.2f%% %s\n", 100.0 * gsHpEvCount[i] / total, gsHpEvName[i]);
	}
	if (gsHpEvOther) {
		fprintf(f, "event    %.2f%% (other)\n", 100.0 * gsHpEvOther / total);
	}
	// CPU samples by 64-byte block, then by exact PC (key bit 0 = Thumb).
	static uint32_t pairs[GS_HP_SLOTS][2];
	int n = 0;
	int s;
	for (s = 0; s < GS_HP_SLOTS; ++s) {
		if (!gsHpCount[s]) {
			continue;
		}
		uint32_t block = (gsHpKey[s] & ~63u) | (gsHpKey[s] & 1u);
		int j;
		for (j = 0; j < n && pairs[j][0] != block; ++j) {
		}
		if (j == n) {
			pairs[n][0] = block;
			pairs[n][1] = 0;
			++n;
		}
		pairs[j][1] += gsHpCount[s];
	}
	qsort(pairs, n, sizeof(pairs[0]), _gsHpCmp);
	fprintf(f, "# top 64-byte blocks (%% of all samples)\n");
	for (i = 0; i < n && i < 80; ++i) {
		fprintf(f, "B %08lX %s %.2f%%\n", (unsigned long) (pairs[i][0] & ~1u), (pairs[i][0] & 1) ? "thumb" : "arm",
		        100.0 * pairs[i][1] / total);
	}
	n = 0;
	for (s = 0; s < GS_HP_SLOTS; ++s) {
		if (gsHpCount[s]) {
			pairs[n][0] = gsHpKey[s];
			pairs[n][1] = gsHpCount[s];
			++n;
		}
	}
	qsort(pairs, n, sizeof(pairs[0]), _gsHpCmp);
	fprintf(f, "# top PCs (%% of all samples)\n");
	for (i = 0; i < n && i < 120; ++i) {
		fprintf(f, "P %08lX %s %.2f%%\n", (unsigned long) (pairs[i][0] & ~1u), (pairs[i][0] & 1) ? "thumb" : "arm",
		        100.0 * pairs[i][1] / total);
	}
	fclose(f);
}

/* Training mode (perf builds, sdmc:/3ds/mgba/train.on, optionally holding a
 * threshold in ms, default 16): the same sampler all through normal play,
 * each sample kept in the current frame's buffer; at the frame's end
 * (gsTrainFrame, gui-runner) the buffer goes into the profile only if the
 * frame's emulation took longer than the threshold. Every ~30 s train.log is
 * rewritten: where the slow frames' time went (events, 64-byte blocks, PCs),
 * a histogram of all frames' times and the last slow frames with their
 * dominant block. The first slow frame dominated by an IWRAM block not seen
 * before also saves IWRAM (train_iw_<block>.bin), to read the overlay code
 * there. Determinism checks are off (state loads keep the player's input).
 */
#define GS_TR_RING 192
static uint32_t gsTrRing[2][GS_TR_RING];
static volatile int gsTrLen[2];
static volatile int gsTrCur;
static float gsTrThreshold = 16.0f;
static int gsTrChecked;
static bool gsTrStarted;
static uint32_t gsTrFrames, gsTrSlow, gsTrRingFull;
static double gsTrSlowMs;
static uint32_t gsTrHist[12]; // < 8, 8-10, ..., >= 28 ms
#define GS_TR_LIST 400
struct GsTrSlow {
	uint32_t frame;
	float ms;
	uint32_t block;
	uint32_t share; // % of the frame's samples in that block
};
static struct GsTrSlow gsTrList[GS_TR_LIST];
// The session's 200 slowest frames (unordered: the fastest of them is replaced).
#define GS_TR_WORST 200
static struct GsTrSlow gsTrWorst[GS_TR_WORST];
static uint32_t gsTrListN;
#define GS_TR_DUMPS 32
static uint32_t gsTrDumped[GS_TR_DUMPS];
static int gsTrDumpedN;

// Sample codes: PC key (bit 0 Thumb), 0xF0000000 frontend, 0xE00000xx event.
static void _gsTrSample(void) {
	uint32_t code;
	if (gsHostFront) {
		code = 0xF0000000u;
	} else {
		const char* ev = (const char*) gsHostEvent;
		if (ev) {
			int i;
			for (i = 0; i < GS_HP_EVENTS && gsHpEvName[i] && gsHpEvName[i] != ev; ++i) {
			}
			if (i == GS_HP_EVENTS) {
				i = GS_HP_EVENTS - 1;
			} else if (!gsHpEvName[i]) {
				gsHpEvName[i] = ev;
			}
			code = 0xE0000000u | i;
		} else {
			struct ARMCore* cpu = gsHpCpu;
			if (!cpu) {
				return;
			}
			bool thumb = cpu->executionMode == MODE_THUMB;
			code = ((uint32_t) (cpu->gprs[ARM_PC] - (thumb ? WORD_SIZE_THUMB : WORD_SIZE_ARM)) & ~1u) | (thumb ? 1u : 0u);
		}
	}
	int b = gsTrCur;
	int n = gsTrLen[b];
	if (n < GS_TR_RING) {
		gsTrRing[b][n] = code;
		gsTrLen[b] = n + 1;
	} else {
		++gsTrRingFull;
	}
}

static void _gsTrAdd(uint32_t code) {
	++gsHpTotal;
	if (code == 0xF0000000u) {
		++gsHpFrontCount;
		return;
	}
	if ((code & 0xFFFFFF00u) == 0xE0000000u) {
		++gsHpEvCount[code & 0xFF];
		return;
	}
	++gsHpCpuCount;
	uint32_t slot = (code * 2654435761u) >> GS_HP_SLOT_SHIFT;
	int p;
	for (p = 0; p < GS_HP_PROBE; ++p) {
		uint32_t s = (slot + p) & (GS_HP_SLOTS - 1);
		if (!gsHpCount[s]) {
			gsHpKey[s] = code;
			gsHpCount[s] = 1;
			return;
		}
		if (gsHpKey[s] == code) {
			++gsHpCount[s];
			return;
		}
	}
	++gsHpDropped;
}

// What the natives have done since the start (train.log, perf_det.log).
void gsNativeCounters(FILE* f) {
	extern unsigned gsTriSpans, gsTriTexels, gsTriRowsRun, gsTriSetups, gsFlatRows, gsTilesDone, gsDeltaPixels, gsHalveBlocks, gsDarkenPasses;
	extern unsigned gsFxEntries, gsBlendEntries, gsBlendUnits, gsBlendSteps, gsBlendGenericSteps, gsRunSteps, gsGs2Fmt2Runs, gsBlendPrologues, gsBlendRows, gsDmaBatchedUnits, gsDmaBulkUnits;
	fprintf(f, "natives: triRuns=%u triRows=%u texels=%u triSetups=%u flatRows=%u tiles=%u delta=%u halve=%u darken=%u fx=%u prologues=%u blendRows=%u blendRuns=%u blendUnits=%u blendSteps=%u blendGeneric=%u runs=%u decomp=%u dmaBatched=%u dmaBulk=%u\n",
	        gsTriSpans, gsTriRowsRun, gsTriTexels, gsTriSetups, gsFlatRows, gsTilesDone, gsDeltaPixels, gsHalveBlocks, gsDarkenPasses,
	        gsFxEntries, gsBlendPrologues, gsBlendRows, gsBlendEntries, gsBlendUnits, gsBlendSteps, gsBlendGenericSteps, gsRunSteps, gsGs2Fmt2Runs, gsDmaBatchedUnits, gsDmaBulkUnits);
}

static void _gsTrWrite(void) {
	FILE* f = fopen("sdmc:/3ds/mgba/train.log", "w");
	if (!f) {
		return;
	}
	fprintf(f, "# training: sampler %s, frames=%lu slow(>%.1f ms)=%lu avg slow %.2f ms, samples=%lu dropped=%lu ringFull=%lu\n",
	        gsHpThread ? "on" : "NOT STARTED", (unsigned long) gsTrFrames, gsTrThreshold, (unsigned long) gsTrSlow, gsTrSlow ? gsTrSlowMs / gsTrSlow : 0.0,
	        (unsigned long) gsHpTotal, (unsigned long) gsHpDropped, (unsigned long) gsTrRingFull);
	fprintf(f, "# all frames by emulation ms: <8");
	int i;
	for (i = 1; i < 11; ++i) {
		fprintf(f, " %d-%d", 6 + 2 * i, 8 + 2 * i);
	}
	fprintf(f, " >=28\nH");
	for (i = 0; i < 12; ++i) {
		fprintf(f, " %lu", (unsigned long) gsTrHist[i]);
	}
	fprintf(f, "\n");
	gsNativeCounters(f);
	fprintf(f, "# slow frames' samples:\n");
	double total = gsHpTotal ? gsHpTotal : 1;
	fprintf(f, "frontend %.2f%%\ncpu      %.2f%%\n", 100.0 * gsHpFrontCount / total, 100.0 * gsHpCpuCount / total);
	for (i = 0; i < GS_HP_EVENTS && gsHpEvName[i]; ++i) {
		fprintf(f, "event    %.2f%% %s\n", 100.0 * gsHpEvCount[i] / total, gsHpEvName[i]);
	}
	static uint32_t pairs[GS_HP_SLOTS][2];
	int n = 0;
	int s;
	for (s = 0; s < GS_HP_SLOTS; ++s) {
		if (!gsHpCount[s]) {
			continue;
		}
		uint32_t block = (gsHpKey[s] & ~63u) | (gsHpKey[s] & 1u);
		int j;
		for (j = 0; j < n && pairs[j][0] != block; ++j) {
		}
		if (j == n) {
			pairs[n][0] = block;
			pairs[n][1] = 0;
			++n;
		}
		pairs[j][1] += gsHpCount[s];
	}
	qsort(pairs, n, sizeof(pairs[0]), _gsHpCmp);
	fprintf(f, "# top 64-byte blocks (%% of slow frames' samples)\n");
	for (i = 0; i < n && i < 80; ++i) {
		fprintf(f, "B %08lX %s %.2f%%\n", (unsigned long) (pairs[i][0] & ~1u), (pairs[i][0] & 1) ? "thumb" : "arm",
		        100.0 * pairs[i][1] / total);
	}
	n = 0;
	for (s = 0; s < GS_HP_SLOTS; ++s) {
		if (gsHpCount[s]) {
			pairs[n][0] = gsHpKey[s];
			pairs[n][1] = gsHpCount[s];
			++n;
		}
	}
	qsort(pairs, n, sizeof(pairs[0]), _gsHpCmp);
	fprintf(f, "# top PCs (%% of slow frames' samples)\n");
	for (i = 0; i < n && i < 120; ++i) {
		fprintf(f, "P %08lX %s %.2f%%\n", (unsigned long) (pairs[i][0] & ~1u), (pairs[i][0] & 1) ? "thumb" : "arm",
		        100.0 * pairs[i][1] / total);
	}
	int k0;
	fprintf(f, "# worst frames: frame ms block share%%\n");
	for (k0 = 0; k0 < GS_TR_WORST; ++k0) {
		const struct GsTrSlow* e = &gsTrWorst[k0];
		if (e->frame) {
			fprintf(f, "W %lu %.1f %08lX %s %lu%%\n", (unsigned long) e->frame, e->ms, (unsigned long) (e->block & ~1u),
			        (e->block & 1) ? "thumb" : "arm", (unsigned long) e->share);
		}
	}
	fprintf(f, "# last slow frames: frame ms block share%% (dump = IWRAM saved)\n");
	uint32_t first = gsTrListN > GS_TR_LIST ? gsTrListN - GS_TR_LIST : 0;
	uint32_t k;
	for (k = first; k < gsTrListN; ++k) {
		const struct GsTrSlow* e = &gsTrList[k % GS_TR_LIST];
		fprintf(f, "S %lu %.1f %08lX %s %lu%%\n", (unsigned long) e->frame, e->ms, (unsigned long) (e->block & ~1u),
		        (e->block & 1) ? "thumb" : "arm", (unsigned long) e->share);
	}
	fclose(f);
}

// Whether training is on (train.on, read once): video.c skips determinism checks.
bool gsTrainActive(void) {
	if (!gsTrChecked) {
		gsTrChecked = 1;
		FILE* on = fopen("sdmc:/3ds/mgba/train.on", "r");
		if (on) {
			float t;
			if (fscanf(on, "%f", &t) == 1 && t > 1.0f) {
				gsTrThreshold = t;
			}
			fclose(on);
			gsTrOn = true;
			// A first line at once: if nothing more ever comes, the per-frame
			// call (gsTrainFrame) never ran.
			FILE* f = fopen("sdmc:/3ds/mgba/train.log", "w");
			if (f) {
				fprintf(f, "# train.on read (threshold %.1f ms), waiting for frames\n", gsTrThreshold);
				fclose(f);
			}
		}
	}
	return gsTrOn;
}

// Each frame's end (gui-runner): `ms` is the frame's emulation time.
void gsTrainFrame(struct ARMCore* cpu, float ms) {
	if (!gsTrainActive() || !cpu) {
		return;
	}
	if (!gsTrStarted) {
		// Once: the sampler (core 0, as for hostprof.on, else any core), and
		// a first train.log right away saying how it went. Frames are counted
		// (histogram, slow list) even without it.
		gsTrStarted = true;
		gsHpCpu = cpu;
		memset(gsHpEvName, 0, sizeof(gsHpEvName));
		gsHpRun = true;
		if (!gsHpThread) {
			gsHpThread = threadCreate(_gsHpThread, NULL, 0x1000, 0x18, 0, false);
			if (!gsHpThread) {
				gsHpThread = threadCreate(_gsHpThread, NULL, 0x1000, 0x18, -2, false);
			}
		}
		gsHpActive = gsHpThread != NULL;
		_gsTrWrite();
		return;
	}
	gsHpCpu = cpu;
	int b = gsTrCur;
	gsTrCur = b ^ 1;
	gsTrLen[b ^ 1] = 0;
	int n = gsTrLen[b];
	++gsTrFrames;
	int h = ms < 8.0f ? 0 : ms >= 28.0f ? 11 : 1 + (int) ((ms - 8.0f) / 2.0f);
	++gsTrHist[h];
	if (ms > gsTrThreshold && n) {
		++gsTrSlow;
		gsTrSlowMs += ms;
		// The frame's dominant 64-byte block.
		uint32_t best = 0, bestN = 0;
		int i, j;
		for (i = 0; i < n; ++i) {
			uint32_t c = gsTrRing[b][i];
			_gsTrAdd(c);
			if ((c & 0xF0000000u) >= 0xE0000000u) {
				continue;
			}
			uint32_t blk = (c & ~63u) | (c & 1u);
			uint32_t cnt = 0;
			for (j = 0; j < n; ++j) {
				uint32_t d = gsTrRing[b][j];
				if ((d & 0xF0000000u) < 0xE0000000u && ((d & ~63u) | (d & 1u)) == blk) {
					++cnt;
				}
			}
			if (cnt > bestN) {
				bestN = cnt;
				best = blk;
			}
		}
		struct GsTrSlow* e = &gsTrList[gsTrListN % GS_TR_LIST];
		e->frame = gsTrFrames;
		e->ms = ms;
		e->block = best;
		e->share = bestN * 100 / n;
		++gsTrListN;
		// Into the worst list in place of its fastest entry, if slower.
		{
			int w, slot = 0;
			for (w = 1; w < GS_TR_WORST; ++w) {
				if (gsTrWorst[w].ms < gsTrWorst[slot].ms) {
					slot = w;
				}
			}
			if (ms > gsTrWorst[slot].ms) {
				gsTrWorst[slot] = *e;
			}
		}
		// A new IWRAM block: save IWRAM once for it.
		if ((best >> 24) == 3 && (best & ~1u) >= 0x03001300u && bestN * 10 >= (uint32_t) n && gsTrDumpedN < GS_TR_DUMPS) {
			for (i = 0; i < gsTrDumpedN && gsTrDumped[i] != (best & ~1u); ++i) {
			}
			if (i == gsTrDumpedN) {
				gsTrDumped[gsTrDumpedN++] = best & ~1u;
				char path[64];
				snprintf(path, sizeof(path), "sdmc:/3ds/mgba/train_iw_%08lX.bin", (unsigned long) (best & ~1u));
				FILE* f = fopen(path, "wb");
				if (f) {
					struct GBA* gba = (struct GBA*) cpu->master;
					fwrite(gba->memory.iwram, 1, GBA_SIZE_IWRAM, f);
					fclose(f);
				}
			}
		}
	}
	if (gsTrFrames % 1800 == 0) {
		_gsTrWrite();
	}
}
#endif
