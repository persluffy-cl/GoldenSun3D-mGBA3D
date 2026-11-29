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

static void _gsHpSample(void) {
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
#endif
