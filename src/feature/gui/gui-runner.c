/* Copyright (c) 2013-2016 Jeffrey Pfau
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#include "gui-runner.h"

#include <mgba/core/core.h>
#include <mgba/core/serialize.h>
#include "feature/gui/gui-config.h"
#include "feature/gui/cheats.h"
#include <mgba/internal/gba/gba.h>
#include <mgba/internal/gba/input.h>
#include <mgba/internal/gba/renderers/video-software.h>
#include <mgba/gba/interface.h>
#include <mgba-util/gui/file-select.h>
#include <mgba-util/gui/font.h>
#include <mgba-util/gui/menu.h>
#include <mgba-util/image/png-io.h>
#include <mgba-util/memory.h>
#include <mgba-util/vfs.h>

#ifdef __3DS__
#include <3ds.h>
#include <stdio.h>

// Exit trace (builds with -DGS_EXIT_TRACE): each step of closing the app,
// appended to sdmc:/3ds/mgba/exit_trace.log (main.c), to find a hang.
#if defined(__3DS__) && defined(GS_EXIT_TRACE)
void gsExitTrace(const char* what);
#define GS_XT(W) gsExitTrace(W)
#else
#define GS_XT(W)
#endif
// gsCoreMs/gsLastFrameWasSlow are NOT diagnostic-only: gsLastFrameWasSlow
// gates whether the real Golden Sun audio HLE jump (gsTryRealJump /
// gsTryRealJumpBlock1, see m4a_shadow.c and video.c's gsEntryWatch) runs at
// all this frame. Always compiled in, regardless of GS_DIAGNOSTICS.
float gsCoreMs = 0;
bool gsLastFrameWasSlow = false;
#if defined(GS_DIAGNOSTICS) || defined(GS_PERF_LOG)
float gsDrawMs = 0;
float gsRenderMs = 0;
float gsDecompMs = 0;
float gsAudioMs = 0;
float gsDmaMs = 0;
extern float gsRenderAccumMs;
extern float gsDecompAccumMs;
extern float gsAudioAccumMs;
extern float gsDmaAccumMs;
extern float gsFrameLimiterMs;
// DMA breakdown investigation (see dma.c): which region/timing-mode/channel
// is actually generating the DMA cost. Accumulated live during runFrame,
// snapshotted into the "Last" copies right after (same pattern as
// gsRenderMs/gsDmaMs above) since the raw counters get reset for the next
// frame immediately.
extern uint32_t gsDmaDestRegionCount[16];
extern uint32_t gsDmaTimingCount[4];
extern uint32_t gsDmaChannelCount[4];
uint32_t gsDmaDestRegionCountLast[16];
uint32_t gsDmaTimingCountLast[4];
uint32_t gsDmaChannelCountLast[4];
// Everything after gsDrawMs's own measurement ends (OSD/FPS text draw,
// drawEnd() -- which calls C3D_FrameEnd, the actual GPU submit/present) and
// before the next frame's runFrame starts. Added because real-hardware data
// showed frames with normal (~17-19ms) cpu+render+draw+fl totals but actual
// fps as low as 13-20 -- there HAD to be more unmeasured time somewhere in
// the loop, and this is the only remaining untimed span.
float gsPostDrawMs = 0;
// aptMainLoop() + input polling, at the very top of each loop iteration --
// see the comment where this is measured, in mGUIRun's main loop.
float gsTopOfLoopMs = 0;

// Rolling history of the last few seconds of per-frame timings, kept in RAM
// and only ever written to disk once (via gsDumpHistory, called on clean
// exit) — never per-frame, to avoid repeating the earlier SD-card-logging
// performance bug. Lets us catch a transient slowdown (e.g. a specific
// battle effect) without needing to screenshot the on-screen counter at the
// exact right instant.
// ~60s at 60fps, so a one-off dip (e.g. the title -> load-menu transition)
// is still in the window when the 600-frame periodic dump next fires.
#define GS_HISTORY_SIZE 3600
struct GSHistoryEntry {
	float fps;
	float cpuMs;
	float renderMs;
	float drawMs;
	float decompMs;
	float flMs;
	float postMs;
	float topMs;
	float audioMs;
	float dmaMs;
	// The game's menu flag and whether the top screen showed the menu snapshot (main.c).
	uint8_t menuFlag;
	bool topFrozen;
	int16_t underruns;
	int16_t drops;
	int16_t minQueued;
	int16_t rateAdjustBp;
	int32_t memcpyFastBytes;
	int32_t decompFastBytes;
	float proxyWaitMs;
	float proxyRenderMs;
	// The latest finished frame's render thread times (gsDisplay slot): rt
	// is its busy time, rw line 0 to done, rc the copy to the slot.
	float renderWallMs;
	float renderCopyMs;
	float renderPartMs[10];
	uint16_t renderLines;
	uint16_t renderMixLines;
	int16_t detFrame;
	float convWaitMs;
	float uploadMs;
	float eyesMs;
	// Frame of a scripted check spent in a battle (map state).
	bool inBattle;
};
static struct GSHistoryEntry gsHistory[GS_HISTORY_SIZE];
static int gsHistoryIndex = 0;
static int gsHistoryCount = 0;

static void gsHistoryPush(float fps, float cpuMs, float renderMs, float drawMs, float decompMs, float flMs, float postMs, float topMs, float audioMs, float dmaMs) {
	gsHistory[gsHistoryIndex].fps = fps;
	gsHistory[gsHistoryIndex].cpuMs = cpuMs;
	gsHistory[gsHistoryIndex].renderMs = renderMs;
	gsHistory[gsHistoryIndex].drawMs = drawMs;
	gsHistory[gsHistoryIndex].decompMs = decompMs;
	gsHistory[gsHistoryIndex].flMs = flMs;
	gsHistory[gsHistoryIndex].postMs = postMs;
	gsHistory[gsHistoryIndex].topMs = topMs;
	gsHistory[gsHistoryIndex].audioMs = audioMs;
	gsHistory[gsHistoryIndex].dmaMs = dmaMs;
#ifdef __3DS__
	extern uint8_t gsUiMenuFlagNow;
	extern bool gsTopFrozenNow;
	gsHistory[gsHistoryIndex].menuFlag = gsUiMenuFlagNow;
	gsHistory[gsHistoryIndex].topFrozen = gsTopFrozenNow;
	extern int gsAudioUnderrunCount;
	extern int gsAudioDropCount;
	extern int gsAudioMinQueued;
	gsHistory[gsHistoryIndex].underruns = gsAudioUnderrunCount;
	gsHistory[gsHistoryIndex].drops = gsAudioDropCount;
	gsHistory[gsHistoryIndex].minQueued = gsAudioMinQueued;
	extern int gsAudioRateAdjustBp;
	gsHistory[gsHistoryIndex].rateAdjustBp = gsAudioRateAdjustBp;
	extern int gsMemcpyFastBytes;
	gsHistory[gsHistoryIndex].memcpyFastBytes = gsMemcpyFastBytes;
	gsMemcpyFastBytes = 0;
	extern int gsDecompFastBytes;
	gsHistory[gsHistoryIndex].decompFastBytes = gsDecompFastBytes;
	gsDecompFastBytes = 0;
	extern float gsProxyWaitMs;
	extern float gsProxyRenderMs;
	gsHistory[gsHistoryIndex].proxyWaitMs = gsProxyWaitMs;
	gsHistory[gsHistoryIndex].proxyRenderMs = gsProxyRenderMs;
#ifdef __3DS__
	{
		const struct GsDisplaySlot* slot = &gsDisplay[gsFramesRendered & 1];
		if (slot->frame) {
			gsHistory[gsHistoryIndex].proxyRenderMs = slot->busyMs;
		}
		gsHistory[gsHistoryIndex].renderWallMs = slot->wallMs;
		gsHistory[gsHistoryIndex].renderCopyMs = slot->copyMs;
		memcpy(gsHistory[gsHistoryIndex].renderPartMs, slot->partMs, sizeof(slot->partMs));
		gsHistory[gsHistoryIndex].renderLines = slot->lines;
		gsHistory[gsHistoryIndex].renderMixLines = slot->mixLines;
	}
#endif
	extern int gsDeterminismFrameIndex(void);
	gsHistory[gsHistoryIndex].detFrame = gsDeterminismFrameIndex();
	extern float gsStereoConvWaitMs, gsStereoUploadMs, gsStereoEyesMs;
	gsHistory[gsHistoryIndex].convWaitMs = gsStereoConvWaitMs;
	gsHistory[gsHistoryIndex].uploadMs = gsStereoUploadMs;
	gsHistory[gsHistoryIndex].eyesMs = gsStereoEyesMs;
	extern bool gsDeterminismInBattle(void);
	gsHistory[gsHistoryIndex].inBattle = gsDeterminismInBattle();
	gsProxyWaitMs = 0;
	gsProxyRenderMs = 0;
	gsAudioUnderrunCount = 0;
	gsAudioDropCount = 0;
	gsAudioMinQueued = -1;
#endif
	gsHistoryIndex = (gsHistoryIndex + 1) % GS_HISTORY_SIZE;
	if (gsHistoryCount < GS_HISTORY_SIZE) {
		++gsHistoryCount;
	}
}
#endif // GS_DIAGNOSTICS || GS_PERF_LOG

#if defined(GS_DIAGNOSTICS) || defined(GS_PERF_LOG)
// Battle drop report (sdmc:/3ds/mgba/battle_perf.log): for each battle
// (video mode 1), its frame count and average times, and every run of slow
// frames (core + draw over 16.7ms) with when it started (seconds into the
// battle), how long it lasted and which part of the time grew: core
// (emulated GBA CPU, incl. audio HLE and DMA), audio, DMA, draw, decomp.
// Written when the battle ends (that frame's stall doesn't matter then).
#define GS_BT_RUNS 256
// Filled by video.c's slow-frame PC sampler (frames after a slow one).
uint32_t gsPcCategory[5];
uint32_t gsPcFrameKey[256], gsPcFrameCount[256];
#define GS_BT_BLOCKS 48

#ifdef GS_HOST_TIME
// Filled by arm.c's ARMRunLoop (ticks and call counts, see GS_HT_* there:
// run loop, event processing, blend, particles, mixer output + division,
// fade natives; declined native calls apart; one native call in 8 timed),
// core/timing.c (per event type, keyed by name, one event in 4 timed),
// audio.c (inside the sample event) and dma.c (events and units per
// channel). Sampled times are scaled up to all the calls counted.
uint64_t gsHtTicks[6], gsHtMissTicks[6];
uint32_t gsHtCalls[6], gsHtMissCalls[6];
uint32_t gsHtTimedCalls[6], gsHtTimedMiss[6];
uint32_t gsHtSteps;
#define GS_HT_EVENTS 16
extern const char* gsHtEvName[GS_HT_EVENTS];
extern uint64_t gsHtEvTicks[GS_HT_EVENTS];
extern uint32_t gsHtEvCalls[GS_HT_EVENTS], gsHtEvTimed[GS_HT_EVENTS];
extern uint64_t gsHtAudTicks[5];
extern uint32_t gsHtAudTimed;
extern uint32_t gsHtDmaEv[4], gsHtDmaUnits[4];
// In ms, tick reads taken out: interpreter (run loop minus native calls),
// events, the four native families (calls that ran, then calls that
// declined), rest of runFrame; and each event type.
#define GS_HTF_N 11
static const char* const gsHtfNames[GS_HTF_N] = { "interp", "ev", "blend", "part", "mix", "fade",
	                                              "blendMiss", "partMiss", "mixMiss", "fadeMiss", "other" };
static const char* const gsHtAudNames[5] = { "mix", "write", "crc", "post", "sync" };
struct GsHtSums {
	float ms[GS_HTF_N];
	float evMs[GS_HT_EVENTS];
	double steps, batches, ok, miss;
	double evN[GS_HT_EVENTS];
	// Sample event parts: summed us over audTimed timed events.
	double audUs[5], audTimed;
	double dmaEv[4], dmaUnits[4];
};
static struct GsHtSums gsHtFrame, gsBtHt;
// The determinism check's frames, map [0] and scripted battle [1] (perf_det.log).
static struct GsHtSums gsDetHt[2];
static int gsDetHtN[2];
static float gsHtTickCost = -1;

static void gsHtAdd(struct GsHtSums* sum) {
	int k;
	for (k = 0; k < GS_HTF_N; ++k) {
		sum->ms[k] += gsHtFrame.ms[k];
	}
	for (k = 0; k < GS_HT_EVENTS; ++k) {
		sum->evMs[k] += gsHtFrame.evMs[k];
		sum->evN[k] += gsHtFrame.evN[k];
	}
	for (k = 0; k < 5; ++k) {
		sum->audUs[k] += gsHtFrame.audUs[k];
	}
	for (k = 0; k < 4; ++k) {
		sum->dmaEv[k] += gsHtFrame.dmaEv[k];
		sum->dmaUnits[k] += gsHtFrame.dmaUnits[k];
	}
	sum->audTimed += gsHtFrame.audTimed;
	sum->steps += gsHtFrame.steps;
	sum->batches += gsHtFrame.batches;
	sum->ok += gsHtFrame.ok;
	sum->miss += gsHtFrame.miss;
}

// Time of all `count` calls from the `timed` ones (each read pair costs c).
static float _gsHtScale(uint64_t ticks, uint32_t count, uint32_t timed, float c) {
	if (!timed) {
		return 0;
	}
	return ((float) ticks - c * timed) * count / timed;
}

// Splits the frame's core time; returns it without the tick reads' cost.
static float gsHtFrameSplit(float coreMs) {
	if (gsHtTickCost < 0) {
		u64 t0 = svcGetSystemTick(), t = t0;
		int i;
		for (i = 0; i < 4096; ++i) {
			t = svcGetSystemTick();
		}
		gsHtTickCost = (float) (t - t0) / 4096;
	}
	float c = gsHtTickCost;
	float ms = 1.0f / CPU_TICKS_PER_MSEC;
	struct GsHtSums* h = &gsHtFrame;
	uint32_t batches = gsHtCalls[0];
	uint32_t ok = 0, miss = 0, timedNat = 0, timedEv = 0;
	float natives = 0;
	int k;
	for (k = 2; k < 6; ++k) {
		float okT = _gsHtScale(gsHtTicks[k], gsHtCalls[k], gsHtTimedCalls[k], c);
		float missT = _gsHtScale(gsHtMissTicks[k], gsHtMissCalls[k], gsHtTimedMiss[k], c);
		h->ms[k] = okT * ms;
		h->ms[k + 4] = missT * ms;
		natives += okT + missT;
		ok += gsHtCalls[k];
		miss += gsHtMissCalls[k];
		timedNat += gsHtTimedCalls[k] + gsHtTimedMiss[k];
	}
	for (k = 0; k < GS_HT_EVENTS; ++k) {
		h->evMs[k] = _gsHtScale(gsHtEvTicks[k], gsHtEvCalls[k], gsHtEvTimed[k], c) * ms;
		h->evN[k] = gsHtEvCalls[k];
		timedEv += gsHtEvTimed[k];
	}
	for (k = 0; k < 5; ++k) {
		h->audUs[k] = ((float) gsHtAudTicks[k] - c * gsHtAudTimed) * ms * 1000.0f;
	}
	h->audTimed = gsHtAudTimed;
	for (k = 0; k < 4; ++k) {
		h->dmaEv[k] = gsHtDmaEv[k];
		h->dmaUnits[k] = gsHtDmaUnits[k];
	}
	// Reads: 3 per batch (1 inside the loop window, 2 around events), 2 per
	// timed native call and timed event, 6 per split sample event.
	h->ms[0] = ((float) gsHtTicks[0] - c * batches - 2.0f * c * timedNat - natives) * ms;
	h->ms[1] = ((float) gsHtTicks[1] - c * batches - 2.0f * c * timedEv - 6.0f * c * gsHtAudTimed) * ms;
	coreMs -= c * (3.0f * batches + 2.0f * (timedNat + timedEv) + 6.0f * gsHtAudTimed) * ms;
	h->ms[GS_HTF_N - 1] = coreMs;
	for (k = 0; k < GS_HTF_N - 1; ++k) {
		h->ms[GS_HTF_N - 1] -= h->ms[k];
	}
	h->steps = gsHtSteps;
	h->batches = batches;
	h->ok = ok;
	h->miss = miss;
	memset(gsHtTicks, 0, sizeof(gsHtTicks));
	memset(gsHtCalls, 0, sizeof(gsHtCalls));
	memset(gsHtMissTicks, 0, sizeof(gsHtMissTicks));
	memset(gsHtMissCalls, 0, sizeof(gsHtMissCalls));
	memset(gsHtTimedCalls, 0, sizeof(gsHtTimedCalls));
	memset(gsHtTimedMiss, 0, sizeof(gsHtTimedMiss));
	memset(gsHtEvTicks, 0, sizeof(gsHtEvTicks));
	memset(gsHtEvCalls, 0, sizeof(gsHtEvCalls));
	memset(gsHtEvTimed, 0, sizeof(gsHtEvTimed));
	memset(gsHtAudTicks, 0, sizeof(gsHtAudTicks));
	gsHtAudTimed = 0;
	memset(gsHtDmaEv, 0, sizeof(gsHtDmaEv));
	memset(gsHtDmaUnits, 0, sizeof(gsHtDmaUnits));
	gsHtSteps = 0;
	return coreMs;
}

static void gsHtPrint(FILE* f, const char* indent, const struct GsHtSums* sum, float n) {
	fprintf(f, "%shost ms/frame:", indent);
	int k;
	for (k = 0; k < GS_HTF_N; ++k) {
		fprintf(f, " %s=%.2f", gsHtfNames[k], sum->ms[k] / n);
	}
	fprintf(f, " | per frame: steps=%.0f batches=%.0f natcalls ok=%.0f miss=%.0f\n", sum->steps / n,
	        sum->batches / n, sum->ok / n, sum->miss / n);
	fprintf(f, "%s  events ms/frame (count):", indent);
	for (k = 0; k < GS_HT_EVENTS; ++k) {
		if (sum->evN[k] > 0) {
			fprintf(f, " %s=%.2f (%.0f)", gsHtEvName[k] ? gsHtEvName[k] : "others", sum->evMs[k] / n, sum->evN[k] / n);
		}
	}
	fprintf(f, "\n%s  sample event us (of %.0f timed):", indent, sum->audTimed);
	double a = sum->audTimed ? sum->audTimed : 1;
	for (k = 0; k < 5; ++k) {
		fprintf(f, " %s=%.2f", gsHtAudNames[k], sum->audUs[k] / a);
	}
	fprintf(f, " | dma per frame (events/units):");
	for (k = 0; k < 4; ++k) {
		fprintf(f, " ch%d=%.0f/%.0f", k, sum->dmaEv[k] / n, sum->dmaUnits[k] / n);
	}
	fprintf(f, "\n");
}
#endif

#ifdef __3DS__
struct GsBtRender {
	int n;
	float fps, cpu, wait, busy, wall, copy, part[10], lines, mixLines;
};
#endif

struct GSBattleRun {
#ifdef __3DS__
	// Its frames' render thread times, and whether 3D was on as it started.
	struct GsBtRender render;
	bool stereo;
#endif
	int start, len;
	float maxTotal, sumCore, sumDraw, sumAudio, sumDma, sumDecomp;
	uint32_t pc[5];
	// Hottest 64-byte blocks of the run (key = block << 1 | thumb).
	uint32_t blockKey[GS_BT_BLOCKS], blockCount[GS_BT_BLOCKS];
	uint8_t phase;
#ifdef GS_HOST_TIME
	struct GsHtSums ht;
#endif
};
static struct GSBattleRun gsBtRuns[GS_BT_RUNS];
static int gsBtNRuns = 0;
static int gsBtFrames = 0;
static int gsBtSlow = 0;
static int gsBtGap = 0;
static float gsBtSumCore = 0, gsBtSumDraw = 0, gsBtSumAudio = 0, gsBtSumDma = 0;
static int gsBtNumber = 0;
static int gsBtOutFrames = 0;
#ifdef __3DS__
// Render thread times over the battle's frames, [0] 3D off, [1] 3D on.
static struct GsBtRender gsBtRender[2];

static void gsBtRenderAdd(struct GsBtRender* br, const struct GSHistoryEntry* e) {
	++br->n;
	br->fps += e->fps;
	br->cpu += e->cpuMs;
	br->wait += e->proxyWaitMs;
	br->busy += e->proxyRenderMs;
	br->wall += e->renderWallMs;
	br->copy += e->renderCopyMs;
	int k;
	for (k = 0; k < 10; ++k) {
		br->part[k] += e->renderPartMs[k];
	}
	br->lines += e->renderLines;
	br->mixLines += e->renderMixLines;
}

static void gsBtRenderPrint(FILE* f, const char* label, const struct GsBtRender* br) {
	float m = (float) br->n;
	fprintf(f, "%s frames=%d fps=%.2f cpu=%.2f wait=%.2f busy=%.2f wall=%.2f copy=%.2f spr=%.2f comp=%.2f mix=%.2f post=%.2f ui=%.2f uichk=%.2f uispr=%.2f st=%.2f pre=%.2f out=%.2f lines=%.0f mixl=%.0f\n",
	        label, br->n, br->fps / m, br->cpu / m, br->wait / m, br->busy / m, br->wall / m, br->copy / m, br->part[0] / m,
	        br->part[1] / m, br->part[2] / m, br->part[3] / m, br->part[4] / m, br->part[6] / m, br->part[7] / m,
	        br->part[5] / m, br->part[8] / m, br->part[9] / m, br->lines / m, br->mixLines / m);
}
#endif

// IWRAM copies taken during slow runs whose hottest block was in IWRAM (the
// battle code there is swapped in and out), one per 1KB region per session,
// written as bt_iwram_<pc>.bin with the battle's report.
#define GS_BT_SNAPS 8
static uint8_t gsBtSnap[GS_BT_SNAPS][0x8000];
static uint32_t gsBtSnapPc[GS_BT_SNAPS];
static int gsBtNSnaps = 0;
static uint8_t gsBtSnapRegionDone[32];

static void gsBattleSnapIwram(struct GBA* gba, const uint32_t* key, const uint32_t* count) {
	int best = -1, s;
	for (s = 0; s < 256; ++s) {
		uint32_t a = (key[s] >> 1) << 6;
		if (count[s] && (a >> 24) == 0x03 && (best < 0 || count[s] > count[best])) {
			best = s;
		}
	}
	if (best < 0 || count[best] < 8 || gsBtNSnaps == GS_BT_SNAPS) {
		return;
	}
	uint32_t a = (key[best] >> 1) << 6;
	int region = (a >> 10) & 31;
	if (gsBtSnapRegionDone[region]) {
		return;
	}
	gsBtSnapRegionDone[region] = 1;
	memcpy(gsBtSnap[gsBtNSnaps], gba->memory.iwram, 0x8000);
	gsBtSnapPc[gsBtNSnaps] = a;
	++gsBtNSnaps;
}

static void gsBattleReportFlush(void) {
	int n;
	for (n = 0; n < gsBtNSnaps; ++n) {
		char path[64];
		snprintf(path, sizeof(path), "sdmc:/3ds/mgba/bt_iwram_%08X.bin", (unsigned) gsBtSnapPc[n]);
		FILE* sf = fopen(path, "wb");
		if (sf) {
			fwrite(gsBtSnap[n], 1, 0x8000, sf);
			fclose(sf);
		}
	}
	gsBtNSnaps = 0;
	FILE* f = fopen("sdmc:/3ds/mgba/battle_perf.log", "a");
	if (f) {
		float n = gsBtFrames ? (float) gsBtFrames : 1.0f;
		extern unsigned gsBlendUnits;
		extern unsigned gsBlendEntries;
		fprintf(f, "battle %d: %d frames (%.1fs) slow=%d (%.1f%%) avg core=%.2fms draw=%.2fms audio=%.2fms dma=%.2fms blend units/entries (session)=%u/%u\n",
		        gsBtNumber, gsBtFrames, gsBtFrames / 60.0f, gsBtSlow, 100.0f * gsBtSlow / n, gsBtSumCore / n,
		        gsBtSumDraw / n, gsBtSumAudio / n, gsBtSumDma / n, gsBlendUnits, gsBlendEntries);
#ifdef __3DS__
		int d;
		for (d = 0; d < 2; ++d) {
			if (gsBtRender[d].n) {
				gsBtRenderPrint(f, d ? "  render 3d=on " : "  render 3d=off", &gsBtRender[d]);
			}
		}
		memset(gsBtRender, 0, sizeof(gsBtRender));
#endif
#ifdef GS_HOST_TIME
		fprintf(f, "  tick read cost=%.1f ticks (%.3fus)\n", gsHtTickCost, gsHtTickCost * 1000.0f / CPU_TICKS_PER_MSEC);
		gsHtPrint(f, "  all frames ", &gsBtHt, n);
#endif
		int i;
		for (i = 0; i < gsBtNRuns; ++i) {
			struct GSBattleRun* r = &gsBtRuns[i];
			float m = r->len ? (float) r->len : 1.0f;
			uint32_t pcs = r->pc[0] + r->pc[1] + r->pc[2] + r->pc[3] + r->pc[4];
			float pd = pcs ? 100.0f / pcs : 0;
			fprintf(f, "  t=%6.2fs frames=%3d max=%5.2fms avg core=%5.2f draw=%5.2f phase=%u | gba time: halted=%2.0f%% sound=%2.0f%% overlay=%2.0f%% ewram=%2.0f%% rom=%2.0f%%\n",
			        r->start / 60.0f, r->len, r->maxTotal, r->sumCore / m, r->sumDraw / m, r->phase, r->pc[0] * pd,
			        r->pc[1] * pd, r->pc[2] * pd, r->pc[3] * pd, r->pc[4] * pd);
#ifdef __3DS__
			if (r->len >= 3) {
				gsBtRenderPrint(f, r->stereo ? "      render 3d=on " : "      render 3d=off", &r->render);
			}
#endif
#ifdef GS_HOST_TIME
			gsHtPrint(f, "      ", &r->ht, m);
#endif
			// Its top blocks, for runs with enough samples.
			uint32_t work = pcs - r->pc[0];
			if (work >= 50) {
				fprintf(f, "      top:");
				int k;
				for (k = 0; k < 5; ++k) {
					int best = -1, b;
					for (b = 0; b < GS_BT_BLOCKS; ++b) {
						if (r->blockCount[b] && (best < 0 || r->blockCount[b] > r->blockCount[best])) {
							best = b;
						}
					}
					if (best < 0) {
						break;
					}
					fprintf(f, " %08X%s %.0f%%", (r->blockKey[best] >> 1) << 6, (r->blockKey[best] & 1) ? "t" : "a",
					        100.0f * r->blockCount[best] / work);
					r->blockCount[best] = 0;
				}
				fprintf(f, "\n");
			}
		}
		fclose(f);
	}
	gsBtNRuns = gsBtFrames = gsBtSlow = gsBtGap = 0;
	gsBtSumCore = gsBtSumDraw = gsBtSumAudio = gsBtSumDma = 0;
#ifdef GS_HOST_TIME
	memset(&gsBtHt, 0, sizeof(gsBtHt));
#endif
}

static void gsBattleReport(struct mCore* core, float coreMs, float drawMs, float audioMs, float dmaMs, float decompMs) {
	if (core->platform(core) != mPLATFORM_GBA) {
		return;
	}
	struct GBA* gba = core->board;
	bool battle = (gba->memory.io[0] & 7) == 1;
	if (!battle) {
		memset(gsPcCategory, 0, sizeof(gsPcCategory));
		memset(gsPcFrameCount, 0, sizeof(gsPcFrameCount));
		// A few frames out of mode 1 (fades) don't end it.
		if (gsBtFrames && ++gsBtOutFrames > 30) {
			if (gsBtFrames > 60) {
				++gsBtNumber;
				gsBattleReportFlush();
			}
			extern void gsCodeProfBattleEnd(void);
			gsCodeProfBattleEnd();
			gsBtFrames = 0;
			gsBtNRuns = 0;
#ifdef __3DS__
			memset(gsBtRender, 0, sizeof(gsBtRender));
#endif
		}
		return;
	}
	gsBtOutFrames = 0;
	float total = coreMs + drawMs;
	// This frame's sampled categories (sampled only after a slow frame).
	uint32_t pc[5];
	memcpy(pc, gsPcCategory, sizeof(pc));
	memset(gsPcCategory, 0, sizeof(gsPcCategory));
	static uint32_t frameKey[256], frameCount[256];
	memcpy(frameKey, gsPcFrameKey, sizeof(frameKey));
	memcpy(frameCount, gsPcFrameCount, sizeof(frameCount));
	memset(gsPcFrameCount, 0, sizeof(gsPcFrameCount));
	{
		extern void gsCodeProfBattleStart(void);
		extern void gsCodeProfBattleFrame(int frame, int phase);
		if (!gsBtFrames) {
			gsCodeProfBattleStart();
		}
		gsCodeProfBattleFrame(gsBtFrames, ((const uint8_t*) gba->memory.wram)[0x30003]);
	}
	++gsBtFrames;
	gsBtSumCore += coreMs;
	gsBtSumDraw += drawMs;
	gsBtSumAudio += audioMs;
	gsBtSumDma += dmaMs;
#ifdef __3DS__
	{
		extern float gsLastSlider3D;
		gsBtRenderAdd(&gsBtRender[gsLastSlider3D > 0], &gsHistory[(gsHistoryIndex - 1 + GS_HISTORY_SIZE) % GS_HISTORY_SIZE]);
	}
#endif
#ifdef GS_HOST_TIME
	gsHtAdd(&gsBtHt);
#endif
	if (total <= 16.7f) {
		++gsBtGap;
		return;
	}
	++gsBtSlow;
	gsBattleSnapIwram(gba, frameKey, frameCount);
	// Slow frames up to 10 apart belong to one run.
	struct GSBattleRun* r = gsBtNRuns ? &gsBtRuns[gsBtNRuns - 1] : NULL;
	if (!r || gsBtGap > 10) {
		if (gsBtNRuns == GS_BT_RUNS) {
			gsBtGap = 0;
			return;
		}
		r = &gsBtRuns[gsBtNRuns++];
		memset(r, 0, sizeof(*r));
		r->start = gsBtFrames;
		r->phase = ((const uint8_t*) gba->memory.wram)[0x30003];
#ifdef __3DS__
		extern float gsLastSlider3D;
		r->stereo = gsLastSlider3D > 0;
#endif
	}
	gsBtGap = 0;
	++r->len;
#ifdef __3DS__
	gsBtRenderAdd(&r->render, &gsHistory[(gsHistoryIndex - 1 + GS_HISTORY_SIZE) % GS_HISTORY_SIZE]);
#endif
	if (total > r->maxTotal) {
		r->maxTotal = total;
	}
	r->sumCore += coreMs;
	r->sumDraw += drawMs;
	r->sumAudio += audioMs;
	r->sumDma += dmaMs;
	r->sumDecomp += decompMs;
#ifdef GS_HOST_TIME
	gsHtAdd(&r->ht);
#endif
	int c;
	for (c = 0; c < 5; ++c) {
		r->pc[c] += pc[c];
	}
	// Merge the frame's blocks; when full, the run's smallest gives way.
	int s;
	for (s = 0; s < 256; ++s) {
		if (!frameCount[s]) {
			continue;
		}
		int b, slot = -1, smallest = 0;
		for (b = 0; b < GS_BT_BLOCKS; ++b) {
			if (r->blockCount[b] && r->blockKey[b] == frameKey[s]) {
				slot = b;
				break;
			}
			if (r->blockCount[b] < r->blockCount[smallest]) {
				smallest = b;
			}
		}
		if (slot < 0) {
			slot = smallest;
			if (r->blockCount[slot] > frameCount[s]) {
				continue;
			}
			r->blockKey[slot] = frameKey[s];
			r->blockCount[slot] = 0;
		}
		r->blockCount[slot] += frameCount[s];
	}
}

bool gsDetJustEnded = false;

#if defined(__3DS__) && defined(GS_PERF_LOG)
// Where each frame's wall time goes during a determinism check (the "front"
// lines of perf_det.log): every part of the game loop, timed back to back,
// since runFrame and drawFrame alone left ~12 ms of a 50 ms Old 3DS frame
// unaccounted for. GS_FT_LIMIT and GS_FT_BEGIN are parts of GS_FT_DSTART,
// timed in the 3DS frontend's _drawStart.
enum { GS_FT_TOP, GS_FT_CORE, GS_FT_DET, GS_FT_DSTART, GS_FT_DRAW, GS_FT_POST, GS_FT_DEND, GS_FT_TAIL, GS_FT_LIMIT, GS_FT_BEGIN, GS_FT_N };
uint64_t gsFtTicks[GS_FT_N];
static double gsFtSum[2][GS_FT_N + 1]; // + wall
static unsigned gsFtN[2];
static u64 gsFtMark, gsFtFrameStart;
static int gsFtPhase = -1;

static void gsFtLap(int part) {
	u64 now = svcGetSystemTick();
	gsFtTicks[part] += now - gsFtMark;
	gsFtMark = now;
}

// At the top of the loop: closes the previous frame (if it was part of a
// check) and opens the next.
static void gsFtFrameTop(void) {
	u64 now = svcGetSystemTick();
	gsFtTicks[GS_FT_TAIL] += now - gsFtMark;
	u64 wall = now - gsFtFrameStart;
	// Not across the pause menu.
	if (gsFtPhase >= 0 && wall < SYSCLOCK_ARM11) {
		int i;
		for (i = 0; i < GS_FT_N; ++i) {
			gsFtSum[gsFtPhase][i] += (double) gsFtTicks[i];
		}
		gsFtSum[gsFtPhase][GS_FT_N] += (double) wall;
		++gsFtN[gsFtPhase];
	}
	memset(gsFtTicks, 0, sizeof(gsFtTicks));
	gsFtPhase = -1;
	gsFtFrameStart = gsFtMark = now;
}

/* The ARM11's own counters around runFrame during a check (only with
 * sdmc:/3ds/mgba/perfmon.on): cycles plus two events per frame, the pair
 * rotating, so each pair covers 1 / GS_PMU_PAIRS of the frames. They count
 * everything on the emulation's core, so hostprof.on should be off. For the
 * Old 3DS, where an interpreted instruction costs ~230 cycles (no L2): how
 * much of that is cache misses and stalls. "pmu" lines of perf_det.log.
 */
#define GS_PMU_PAIRS 7
static const uint32_t gsPmuEv[GS_PMU_PAIRS][2] = {
	{ PERFCOUNTEREVT_CORE_INST_CACHE_MISS, PERFCOUNTEREVT_CORE_DATA_CACHE_READ_MISS },
	{ PERFCOUNTEREVT_CORE_INST_EXECUTED, PERFCOUNTEREVT_CORE_STALL_BY_LACK_OF_INST },
	{ PERFCOUNTEREVT_CORE_DATA_CACHE_WRITE_MISS, PERFCOUNTEREVT_CORE_STALL_BY_DATA_HAZARD },
	{ PERFCOUNTEREVT_CORE_DATA_CACHE_READ, PERFCOUNTEREVT_CORE_DATA_CACHE_LINE_EVICTION },
	{ PERFCOUNTEREVT_CORE_BRANCH_MISS_PREDICTED, PERFCOUNTEREVT_CORE_MAIN_TLB_MISS },
	{ PERFCOUNTEREVT_CORE_INST_MICRO_TLB_MISS, PERFCOUNTEREVT_CORE_DATA_MICRO_TLB_MISS },
	{ PERFCOUNTEREVT_CORE_STALL_BY_LSU_FULL, PERFCOUNTEREVT_CORE_BRANCH_INST },
};
static const char* const gsPmuName[GS_PMU_PAIRS][2] = {
	{ "icMiss", "dcReadMiss" },
	{ "inst", "stallInst" },
	{ "dcWriteMiss", "stallData" },
	{ "dcRead", "dcEvict" },
	{ "brMispredict", "tlbMiss" },
	{ "iuTlbMiss", "duTlbMiss" },
	{ "stallLsu", "branches" },
};
static int gsPmuState; // 0 not tried yet, 1 on, -1 off
static Result gsPmuErr;
static int gsPmuPair = -1;
static unsigned gsPmuFrame;
static uint64_t gsPmuT0[3];
static double gsPmuSum[2][GS_PMU_PAIRS][3];
static unsigned gsPmuN[2][GS_PMU_PAIRS];

static uint64_t _gsPmuGet(u32 reg) {
	u64 v = 0;
	svcControlPerformanceCounter(&v, PERFCOUNTEROP_GET_VALUE, reg, 0);
	return v;
}

static void gsPmuBefore(void) {
	extern bool gsDeterminismActive(void);
	gsPmuPair = -1;
	if (gsPmuState < 0 || !gsDeterminismActive()) {
		return;
	}
	u64 out;
	if (!gsPmuState) {
		FILE* on = fopen("sdmc:/3ds/mgba/perfmon.on", "r");
		if (!on) {
			gsPmuState = -1;
			return;
		}
		fclose(on);
		gsPmuErr = svcControlPerformanceCounter(&out, PERFCOUNTEROP_ENABLE, 0, 0);
		if (R_FAILED(gsPmuErr)) {
			gsPmuState = -1;
			return;
		}
		svcControlPerformanceCounter(&out, PERFCOUNTEROP_SET_VIRTUAL_COUNTER_ENABLED, 1, 0);
		svcControlPerformanceCounter(&out, PERFCOUNTEROP_SET_EVENT, PERFCOUNTERREG_CORE_CYCLE_COUNTER, PERFCOUNTEREVT_CORE_CYCLE_COUNT);
		gsPmuState = 1;
	}
	int p = gsPmuFrame++ % GS_PMU_PAIRS;
	svcControlPerformanceCounter(&out, PERFCOUNTEROP_SET_EVENT, PERFCOUNTERREG_CORE_COUNT_REG_0, gsPmuEv[p][0]);
	svcControlPerformanceCounter(&out, PERFCOUNTEROP_SET_EVENT, PERFCOUNTERREG_CORE_COUNT_REG_1, gsPmuEv[p][1]);
	gsPmuT0[1] = _gsPmuGet(PERFCOUNTERREG_CORE_COUNT_REG_0);
	gsPmuT0[2] = _gsPmuGet(PERFCOUNTERREG_CORE_COUNT_REG_1);
	gsPmuT0[0] = _gsPmuGet(PERFCOUNTERREG_CORE_CYCLE_COUNTER);
	gsPmuPair = p;
}

static void gsPmuAfter(void) {
	if (gsPmuPair < 0) {
		return;
	}
	uint64_t c = _gsPmuGet(PERFCOUNTERREG_CORE_CYCLE_COUNTER);
	uint64_t a = _gsPmuGet(PERFCOUNTERREG_CORE_COUNT_REG_0);
	uint64_t b = _gsPmuGet(PERFCOUNTERREG_CORE_COUNT_REG_1);
	extern bool gsDeterminismInBattle(void);
	int ph = gsDeterminismInBattle() ? 1 : 0;
	gsPmuSum[ph][gsPmuPair][0] += (double) (c - gsPmuT0[0]);
	gsPmuSum[ph][gsPmuPair][1] += (double) (a - gsPmuT0[1]);
	gsPmuSum[ph][gsPmuPair][2] += (double) (b - gsPmuT0[2]);
	++gsPmuN[ph][gsPmuPair];
	gsPmuPair = -1;
}

static void gsPmuPrint(FILE* f) {
	if (gsPmuState == -1 && R_FAILED(gsPmuErr)) {
		fprintf(f, "  pmu: enable failed %08lX\n", (unsigned long) gsPmuErr);
		return;
	}
	if (gsPmuState != 1) {
		return;
	}
	static const char* names[2] = { "map", "battle" };
	int ph, p;
	for (ph = 0; ph < 2; ++ph) {
		double cyc = 0, n = 0;
		for (p = 0; p < GS_PMU_PAIRS; ++p) {
			cyc += gsPmuSum[ph][p][0];
			n += gsPmuN[ph][p];
		}
		if (!n) {
			continue;
		}
		fprintf(f, "  %s pmu per frame (runFrame, %.0f frames): cycles=%.0f", names[ph], n, cyc / n);
		for (p = 0; p < GS_PMU_PAIRS; ++p) {
			double k = gsPmuN[ph][p] ? 1.0 / gsPmuN[ph][p] : 0;
			fprintf(f, " %s=%.0f %s=%.0f", gsPmuName[p][0], gsPmuSum[ph][p][1] * k, gsPmuName[p][1], gsPmuSum[ph][p][2] * k);
		}
		fprintf(f, "\n");
	}
	memset(gsPmuSum, 0, sizeof(gsPmuSum));
	memset(gsPmuN, 0, sizeof(gsPmuN));
}

static void gsFtPrint(FILE* f) {
	static const char* names[2] = { "map", "battle" };
	int p;
	for (p = 0; p < 2; ++p) {
		if (!gsFtN[p]) {
			continue;
		}
		double k = 1.0 / (gsFtN[p] * (SYSCLOCK_ARM11 / 1000.0));
		const double* s = gsFtSum[p];
		fprintf(f, "  %s front ms/frame (%u): wall=%.2f top=%.2f core=%.2f det=%.2f dstart=%.2f (limit=%.2f fbegin=%.2f) draw=%.2f post=%.2f dend=%.2f tail=%.2f\n",
			names[p], gsFtN[p], s[GS_FT_N] * k, s[GS_FT_TOP] * k, s[GS_FT_CORE] * k, s[GS_FT_DET] * k, s[GS_FT_DSTART] * k,
			s[GS_FT_LIMIT] * k, s[GS_FT_BEGIN] * k, s[GS_FT_DRAW] * k, s[GS_FT_POST] * k, s[GS_FT_DEND] * k, s[GS_FT_TAIL] * k);
	}
	memset(gsFtSum, 0, sizeof(gsFtSum));
	memset(gsFtN, 0, sizeof(gsFtN));
}
#endif

// Appends the frames of the determinism check that just ended to
// perf_det.log, with a summary line, so it doesn't matter how long the
// session runs afterwards (perf_history only keeps the last 3600 frames).
static void gsDumpDetRun(void) {
	extern void gsCodeProfDump(void);
	gsCodeProfDump();
	FILE* f = fopen("sdmc:/3ds/mgba/perf_det.log", "a");
	if (!f) {
		return;
	}
	float sum = 0;
	float drawSum = 0;
	float fpsSum = 0;
	float convSum = 0, uploadSum = 0, eyesSum = 0;
	int n = 0;
	int over = 0;
	// Map vs battle split: [0] walking, [1] in a scripted battle.
	float phaseCpu[2] = { 0 }, phaseDraw[2] = { 0 }, phaseFps[2] = { 0 };
	int phaseN[2] = { 0 }, phaseOver[2] = { 0 };
	int i;
	for (i = 0; i < gsHistoryCount; ++i) {
		struct GSHistoryEntry* e = &gsHistory[(gsHistoryIndex - 1 - i + GS_HISTORY_SIZE) % GS_HISTORY_SIZE];
		if (e->detFrame < 0) {
			if (n) {
				break;
			}
			continue;
		}
		sum += e->cpuMs;
		drawSum += e->drawMs;
		fpsSum += e->fps;
		convSum += e->convWaitMs;
		uploadSum += e->uploadMs;
		eyesSum += e->eyesMs;
		++n;
		if (e->cpuMs > 16.7f) {
			++over;
		}
		int p = e->inBattle ? 1 : 0;
		phaseCpu[p] += e->cpuMs;
		phaseDraw[p] += e->drawMs;
		phaseFps[p] += e->fps;
		++phaseN[p];
		if (e->cpuMs > 16.7f) {
			++phaseOver[p];
		}
	}
	// frames.on: every frame of the run (frames.log), to find the slow ones.
	FILE* on = fopen("sdmc:/3ds/mgba/frames.on", "r");
	if (on) {
		fclose(on);
		FILE* fl = fopen("sdmc:/3ds/mgba/frames.log", "a");
		if (fl) {
			fprintf(fl, "# run of %d frames: detFrame cpuMs drawMs audioMs dmaMs fps menu frozen\n", n);
			for (i = gsHistoryCount - 1; i >= 0; --i) {
				struct GSHistoryEntry* e = &gsHistory[(gsHistoryIndex - 1 - i + GS_HISTORY_SIZE) % GS_HISTORY_SIZE];
				if (e->detFrame < 0) {
					continue;
				}
				fprintf(fl, "%d %.2f %.2f %.2f %.2f %.1f %u %d\n", e->detFrame, e->cpuMs, e->drawMs, e->audioMs, e->dmaMs, e->fps, (unsigned) e->menuFlag, (int) e->topFrozen);
			}
			fclose(fl);
		}
	}
	extern bool gsDmaBatchEnabled;
	extern int gsDeterminismSlot(void);
	extern float gsLastSlider3D;
	float div = n ? (float) n : 1.0f;
	extern unsigned gsMixOutPasses, gsIsqrtRounds, gsMixLoopSamples, gsFadeSteps, gsParticleSkips, gsDivCalls, gsNereidaChunks;
	extern bool gsHleBlendEnabled;
	extern unsigned gsBlendUnits;
	fprintf(f, "run slot=%d frames=%d avgcpu=%.3fms over16.7=%d avgdraw=%.3fms avgfps=%.2f 3d=%.2f conv=%.3f upload=%.3f eyes=%.3f dmaBatch=%d blend=%d units=%u mixout=%u isqrt=%u mixloop=%u fade=%u particles=%u div=%u ner=%u\n",
		gsDeterminismSlot(), n, sum / div, over, drawSum / div, fpsSum / div, gsLastSlider3D, convSum / div, uploadSum / div,
		eyesSum / div, gsDmaBatchEnabled, gsHleBlendEnabled, gsBlendUnits, gsMixOutPasses, gsIsqrtRounds, gsMixLoopSamples, gsFadeSteps, gsParticleSkips, gsDivCalls, gsNereidaChunks);
	{
		extern unsigned gsFadeDbg[6], gsMixClipPasses;
		extern uint32_t gsFadeDbgAddr[2];
		fprintf(f, "  native dbg: fade calls=%u codeMiss=%u unusable=%u noStep=%u (r0=%08X r1=%08X) mixClip=%u\n", gsFadeDbg[0], gsFadeDbg[1],
			gsFadeDbg[2], gsFadeDbg[3], (unsigned) gsFadeDbgAddr[0], (unsigned) gsFadeDbgAddr[1], gsMixClipPasses);
#ifdef GS_PERF_LOG
		extern void gsNativeCounters(FILE* f);
		gsNativeCounters(f);
		extern unsigned gsPsgRuns[5];
		fprintf(f, "  psg (session): runs=%u playing ch1=%u ch2=%u ch3=%u ch4=%u\n", gsPsgRuns[0], gsPsgRuns[1], gsPsgRuns[2],
			gsPsgRuns[3], gsPsgRuns[4]);
		{
			extern unsigned gsIdleHits, gsIdleHalts;
			extern void gsGetIdleLoopInfo(uint32_t* idleLoop, int* optimization, int* failures);
			uint32_t idleLoop;
			int idleOpt, idleFails;
			gsGetIdleLoopInfo(&idleLoop, &idleOpt, &idleFails);
			fprintf(f, "  idle (session): loop=%08X opt=%d (-1 ignore, 0 remove, 1 detect) fails=%d hits=%u halts=%u\n",
				(unsigned) idleLoop, idleOpt, idleFails, gsIdleHits, gsIdleHalts);
			extern unsigned gsMixLoopFail[7], gs2Mix8Passes, gs2Mix8Dbg[4];
			extern uint32_t gs2Mix8SeenOp;
			fprintf(f, "  mixloop (session): entries=%u unusable=%u stops: ram=%u end=%u unreadable=%u event=%u; resumed=%u gs2mix8=%u (calls=%u pc=%u code=%u seen9A8=%u op=%08X)\n",
				gsMixLoopFail[5], gsMixLoopFail[0], gsMixLoopFail[1], gsMixLoopFail[2], gsMixLoopFail[3],
				gsMixLoopFail[4], gsMixLoopFail[6], gs2Mix8Passes, gs2Mix8Dbg[0], gs2Mix8Dbg[1], gs2Mix8Dbg[2], gs2Mix8Dbg[3], (unsigned) gs2Mix8SeenOp);
			extern unsigned gsVidDedupSkips, gsFbFrames, gsTmLazyDone, gsTmMispredict;
			extern uint32_t gsFbHash;
			extern unsigned gs2OutPasses, gs2OutSteps, gs2SynthSteps, gsPsgHoldBatches, gsPsgHoldMiss, gsGs2Fmt2Runs, gsArmChecks, gsArmCheckBad;
			fprintf(f, "  gs2 (session): out=%u outSteps=%u fmt2=%u armcheck=%u/%u synth=%u | psg held batches=%u not=%u | vid dedup=%u fb=%08X/%u tmLazy=%u mispredict=%u\n", gs2OutPasses, gs2OutSteps, gsGs2Fmt2Runs, gsArmChecks, gsArmCheckBad, gs2SynthSteps,
				gsPsgHoldBatches, gsPsgHoldMiss, gsVidDedupSkips, (unsigned) gsFbHash, gsFbFrames, gsTmLazyDone, gsTmMispredict);
			extern unsigned gsJitStats[8];
			extern uint64_t gsJitTranslateTicks;
			extern unsigned gsJitHot;
			extern bool gsJitAbOff;
			fprintf(f, "  jit (session): entries=%u blocks=%u flushes=%u refused=%u retranslated=%u handlerOps=%u translate=%.1fms hot=%u off=%d\n",
				gsJitStats[0], gsJitStats[1], gsJitStats[2], gsJitStats[3], gsJitStats[4], gsJitStats[5],
				(double) gsJitTranslateTicks / (SYSCLOCK_ARM11 / 1000.0), gsJitHot, gsJitAbOff);
		}
#endif
		extern unsigned gsBlendStopFit[9], gsBlendStopRam[9];
		extern uint32_t gsBlendRamR1, gsBlendRamR9;
		extern unsigned gsBlendSteps, gsNereidaSteps, gsBlendGenericSteps, gsIconPasses, gsGlyphUnits, gsRunSteps, gsMixOutStepRuns, gsSlotSkips, gsSynthSteps, gsMatSteps, gsOamScanSteps, gsNibblePasses, gsLzSteps, gsTileCopySteps, gsTileCopyStops, gsFillPasses, gsFindPasses, gsMul16Calls, gsPalAddPasses, gsPalAddStops, gsPalAddMiss, gsBackCopyBytes, gsNibbleRows, gsNibbleRowStops, gsDeadPasses, gsRowCopySteps, gsKeyCopySteps, gsSkipFillPasses, gsNibbleRowParts, gsNibbleTails, gsSlotWalkSkips, gsWordFillSteps, gsWordFillMiss, gsPalScalePasses, gsPhysCalls, gsSinCalls, gsRandCalls, gsLinePasses, gsPackPasses, gsRecolPasses, gsVramFlushBlocks;
		extern uint32_t gsPalAddStopR0, gsPalAddStopR2, gsNibbleRowStopAt, gsWordFillMissAt;
		fprintf(f, "  blend stops (row lead words tile tailStart tail rowEnd - tile2): fit=%u %u %u %u %u %u %u - %u ram=%u %u %u %u %u %u %u (r1=%08X r9=%08X) steps=%u nerSteps=%u genSteps=%u icon=%u glyph=%u run=%u mixSteps=%u slots=%u synth=%u mat=%u oam=%u nib=%u lz=%u tiles=%u/%u fill=%u find=%u mul16=%u pal=%u/%u/%u (r0=%08X r2=%08X) back=%u rows=%u/%u (at=%08X) dead=%u blit=%u/%u skipfill=%u rowParts=%u tails=%u walks=%u wfill=%u/%u (%08X) pscale=%u phys=%u sin=%u rand=%u line=%u pack=%u recol=%u vramblk=%u\n",
			gsBlendStopFit[0], gsBlendStopFit[1], gsBlendStopFit[2], gsBlendStopFit[3], gsBlendStopFit[4], gsBlendStopFit[5],
			gsBlendStopFit[6], gsBlendStopFit[8], gsBlendStopRam[0], gsBlendStopRam[1], gsBlendStopRam[2], gsBlendStopRam[3], gsBlendStopRam[4],
			gsBlendStopRam[5], gsBlendStopRam[6], (unsigned) gsBlendRamR1, (unsigned) gsBlendRamR9, gsBlendSteps, gsNereidaSteps, gsBlendGenericSteps, gsIconPasses, gsGlyphUnits, gsRunSteps, gsMixOutStepRuns, gsSlotSkips, gsSynthSteps, gsMatSteps, gsOamScanSteps, gsNibblePasses, gsLzSteps, gsTileCopySteps, gsTileCopyStops, gsFillPasses, gsFindPasses, gsMul16Calls, gsPalAddPasses, gsPalAddStops, gsPalAddMiss, (unsigned) gsPalAddStopR0, (unsigned) gsPalAddStopR2, gsBackCopyBytes, gsNibbleRows, gsNibbleRowStops, (unsigned) gsNibbleRowStopAt, gsDeadPasses, gsRowCopySteps, gsKeyCopySteps, gsSkipFillPasses, gsNibbleRowParts, gsNibbleTails, gsSlotWalkSkips, gsWordFillSteps, gsWordFillMiss, (unsigned) gsWordFillMissAt, gsPalScalePasses, gsPhysCalls, gsSinCalls, gsRandCalls, gsLinePasses, gsPackPasses, gsRecolPasses, gsVramFlushBlocks);
	}
	if (phaseN[1]) {
		static const char* names[2] = { "map", "battle" };
		int p;
		for (p = 0; p < 2; ++p) {
			float pd = phaseN[p] ? (float) phaseN[p] : 1.0f;
			fprintf(f, "  %s frames=%d avgcpu=%.3fms over16.7=%d avgdraw=%.3fms avgfps=%.2f\n", names[p], phaseN[p],
				phaseCpu[p] / pd, phaseOver[p], phaseDraw[p] / pd, phaseFps[p] / pd);
		}
	}
#ifdef GS_HOST_TIME
	{
		static const char* htNames[2] = { "  map ", "  battle " };
		int p;
		for (p = 0; p < 2; ++p) {
			if (gsDetHtN[p]) {
				gsHtPrint(f, htNames[p], &gsDetHt[p], (float) gsDetHtN[p]);
			}
		}
		memset(gsDetHt, 0, sizeof(gsDetHt));
		memset(gsDetHtN, 0, sizeof(gsDetHtN));
	}
#endif
#if defined(__3DS__) && defined(GS_PERF_LOG)
	gsFtPrint(f);
	gsPmuPrint(f);
	{
		// The actor update's native (gs_particles.c gsTryActorJump).
		extern unsigned gsActorEntries, gsActorSteps, gsVisEntries, gsVisSteps;
		fprintf(f, "  actor native (session): entries=%u steps=%u vis entries=%u steps=%u\n",
		        gsActorEntries, gsActorSteps, gsVisEntries, gsVisSteps);
		// La Edad Perdida's generated native (gs_gen/gs2.inc).
		extern unsigned gsGenGs2Entries, gsGenGs2Steps, gsGenGs2EnEntries, gsGenGs2EnSteps;
		fprintf(f, "  gs2 gen native (session): entries=%u steps=%u english entries=%u steps=%u\n", gsGenGs2Entries,
		        gsGenGs2Steps, gsGenGs2EnEntries, gsGenGs2EnSteps);
		extern unsigned gsTriSpans, gsTriTexels;
		extern unsigned gsHalveBlocks, gsMix4Passes, gsTriRowsRun, gsFlatRows; fprintf(f, "  gs2 triangles (session): entries=%u rows=%u texels=%u flat=%u halve=%u mix4=%u\n", gsTriSpans, gsTriRowsRun, gsTriTexels, gsFlatRows, gsHalveBlocks, gsMix4Passes);
	}
#endif
	fclose(f);
}
#endif

void gsDumpHistory(void) {
#if defined(GS_DIAGNOSTICS) || defined(GS_PERF_LOG)
#ifdef GS_NO_AUDIO_HLE
	FILE* f = fopen("sdmc:/3ds/mgba/perf_history_nohle.log", "w");
#else
	FILE* f = fopen("sdmc:/3ds/mgba/perf_history.log", "w");
#endif
	if (!f) {
		return;
	}
#ifdef __3DS__
	{
		extern void gsGetIdleLoopInfo(uint32_t* idleLoop, int* optimization, int* failures);
		uint32_t idleLoop;
		int optimization, failures;
		gsGetIdleLoopInfo(&idleLoop, &optimization, &failures);
		fprintf(f, "# idleLoop=%08X optimization=%d (-1 ignore, 0 remove, 1 detect) detectionFailures=%d\n", idleLoop, optimization, failures);
		extern void gsGetAudioInfo(int* resolution, int* sampleInterval);
		int audioRes, audioInterval;
		gsGetAudioInfo(&audioRes, &audioInterval);
		fprintf(f, "# gba audio: soundbias resolution=%d sampleInterval=%d -> %d Hz\n", audioRes, audioInterval,
			audioInterval > 0 ? 16777216 / audioInterval : 0);
		extern void gsMeasureSpeedup(float* msSlow, float* msFast);
		float msSlow, msFast;
		gsMeasureSpeedup(&msSlow, &msFast);
		fprintf(f, "# busyLoop speedupOff=%.2fms speedupOn=%.2fms ratio=%.2f (~3 on New3DS if 804MHz works)\n", msSlow, msFast, msFast > 0 ? msSlow / msFast : 0.0f);
		extern void gsDumpDecompInfo(FILE* f);
		gsDumpDecompInfo(f);
		extern bool gsDmaBatchEnabled;
		extern unsigned gsDmaBatchedUnits;
		fprintf(f, "# dma batch: enabled=%d batchedUnits=%u\n", gsDmaBatchEnabled, gsDmaBatchedUnits);
#ifdef GS_PERF_LOG
		extern unsigned gsUiCacheHits, gsUiCacheMisses, gsUiCacheMismatches;
		fprintf(f, "# ui rows: kept=%u composed=%u verify mismatches=%u\n", gsUiCacheHits, gsUiCacheMisses, gsUiCacheMismatches);
#endif
		extern void gsDumpPcSamples(void);
		gsDumpPcSamples();
#ifdef GS_PERF_LOG
		extern void gsMinimapFlushLog(void);
		gsMinimapFlushLog();
#endif
	}
#endif
	int start = (gsHistoryCount < GS_HISTORY_SIZE) ? 0 : gsHistoryIndex;
	int i;
	for (i = 0; i < gsHistoryCount; ++i) {
		int idx = (start + i) % GS_HISTORY_SIZE;
		struct GSHistoryEntry* e = &gsHistory[idx];
		fprintf(f, "%d fps=%.2f cpu=%.2fms render=%.2fms draw=%.2fms decomp=%.2fms fl=%.2fms post=%.2fms top=%.2fms audio=%.2fms dma=%.2fms und=%d drop=%d q=%d rate=%dbp mc=%d dc=%d pw=%.2fms rt=%.2fms rw=%.2fms rc=%.2fms spr=%.2f comp=%.2f mix=%.2f post=%.2f ui=%.2f st=%.2f uichk=%.2f uispr=%.2f pre=%.2f out=%.2f lines=%u mixl=%u dt=%d\n", i, e->fps, e->cpuMs, e->renderMs, e->drawMs, e->decompMs, e->flMs, e->postMs, e->topMs, e->audioMs, e->dmaMs, e->underruns, e->drops, e->minQueued, e->rateAdjustBp, (int) e->memcpyFastBytes, (int) e->decompFastBytes, e->proxyWaitMs, e->proxyRenderMs, e->renderWallMs, e->renderCopyMs, e->renderPartMs[0], e->renderPartMs[1], e->renderPartMs[2], e->renderPartMs[3], e->renderPartMs[4], e->renderPartMs[5], e->renderPartMs[6], e->renderPartMs[7], e->renderPartMs[8], e->renderPartMs[9], e->renderLines, e->renderMixLines, e->detFrame);
	}
	fclose(f);
#endif
}
#endif

#ifdef PSP2
#include <psp2/io/stat.h>
#elif defined(__3DS__)
#include <mgba-util/platform/3ds/3ds-vfs.h>
#endif

#include <sys/time.h>

mLOG_DECLARE_CATEGORY(GUI_RUNNER);
mLOG_DEFINE_CATEGORY(GUI_RUNNER, "GUI Runner", "gui.runner");

#define AUTOSAVE_GRANULARITY 600
#define FPS_GRANULARITY 30
#define FPS_BUFFER_SIZE 4

enum {
	RUNNER_CONTINUE = 1,
	RUNNER_EXIT,
	RUNNER_SAVE_STATE,
	RUNNER_LOAD_STATE,
	RUNNER_SCREENSHOT,
	RUNNER_CONFIG,
	RUNNER_RESET,
	RUNNER_CHEATS,
	RUNNER_COMMAND_MASK = 0xFFFF
};

#define RUNNER_STATE(X) ((X) << 16)

enum {
	SCREENSHOT_VALID = 0x10000,
	SCREENSHOT_INVALID = 0x20000,
};

static const struct mInputPlatformInfo _mGUIKeyInfo = {
	.platformName = "gui",
	.keyId = (const char*[GUI_INPUT_MAX]) {
		"Select",
		"Back",
		"Cancel",
		"Up",
		"Down",
		"Left",
		"Right",
		[mGUI_INPUT_INCREASE_BRIGHTNESS] = "Increase solar brightness",
		[mGUI_INPUT_DECREASE_BRIGHTNESS] = "Decrease solar brightness",
		[mGUI_INPUT_SCREEN_MODE] = "Screen mode",
		[mGUI_INPUT_SCREENSHOT] = "Take screenshot",
		[mGUI_INPUT_FAST_FORWARD_HELD] = "Fast forward (held)",
		[mGUI_INPUT_FAST_FORWARD_TOGGLE] = "Fast forward (toggle)",
		[mGUI_INPUT_MUTE_TOGGLE] = "Mute (toggle)",
	},
	.nKeys = GUI_INPUT_MAX
};

static void _log(struct mLogger*, int category, enum mLogLevel level, const char* format, va_list args);

static struct mGUILogger {
	struct mLogger d;
	struct VFile* vf;
	int logLevel;
} logger = {
	.d = {
		.log = _log
	},
	.vf = NULL,
	.logLevel = 0
};

static bool _testExtensions(const char* name) {
	char ext[PATH_MAX] = {};
	separatePath(name, NULL, NULL, ext);

	if (!strncmp(ext, "sav", PATH_MAX)) {
		return false;
	}
	if (!strncmp(ext, "png", PATH_MAX)) {
		return false;
	}
	if (!strncmp(ext, "ini", PATH_MAX)) {
		return false;
	}
	if (!strncmp(ext, "cheats", PATH_MAX)) {
		return false;
	}
	if (!strncmp(ext, "ss", 2)) {
		return false;
	}

	return true;
}

static void _drawBackground(struct GUIBackground* background, void* context) {
	UNUSED(context);
	struct mGUIBackground* gbaBackground = (struct mGUIBackground*) background;
	if (gbaBackground->p->drawFrame) {
		gbaBackground->p->drawFrame(gbaBackground->p, true);
	}
}

static void _drawState(struct GUIBackground* background, void* id) {
	struct mGUIBackground* gbaBackground = (struct mGUIBackground*) background;
	unsigned stateId = ((uint32_t) id) >> 16;
	if (gbaBackground->p->drawScreenshot) {
		mColor* pixels = gbaBackground->image;
		if (pixels && gbaBackground->screenshotId == (stateId | SCREENSHOT_VALID)) {
			gbaBackground->p->drawScreenshot(gbaBackground->p, pixels, gbaBackground->w, gbaBackground->h, true);
			return;
		} else if (gbaBackground->screenshotId != (stateId | SCREENSHOT_INVALID)) {
			struct VFile* vf = mCoreGetState(gbaBackground->p->core, stateId, false);
			bool success = false;
			unsigned w, h;
			if (vf && isPNG(vf)) {
				png_structp png = PNGReadOpen(vf, PNG_HEADER_BYTES);
				png_infop info = png_create_info_struct(png);
				png_infop end = png_create_info_struct(png);
				success = png && info && end;
				success = success && PNGReadHeader(png, info);
				w = png_get_image_width(png, info);
				h = png_get_image_height(png, info);
				size_t size = w * h * BYTES_PER_PIXEL;
				success = success && (w < 0x4000) && (h < 0x4000);
				if (success) {
					if (size != gbaBackground->imageSize) {
						mappedMemoryFree(pixels, gbaBackground->imageSize);
						pixels = anonymousMemoryMap(size);
						gbaBackground->image = pixels;
						gbaBackground->imageSize = size;
					}
					success = pixels;
				}
				success = success && PNGReadPixels(png, info, pixels, w, h, w);
				if (success) {
					gbaBackground->w = w;
					gbaBackground->h = h;
				}
				success = success && PNGReadFooter(png, end);
				PNGReadClose(png, info, end);
			}
			if (vf) {
				vf->close(vf);
			}
			if (success) {
				gbaBackground->p->drawScreenshot(gbaBackground->p, pixels, w, h, true);
				gbaBackground->screenshotId = stateId | SCREENSHOT_VALID;
			} else {
				gbaBackground->screenshotId = stateId | SCREENSHOT_INVALID;
			}
		}
		if (gbaBackground->p->drawFrame && gbaBackground->screenshotId == (stateId | SCREENSHOT_INVALID)) {
			gbaBackground->p->drawFrame(gbaBackground->p, true);
		}
	}
}

static void _updateLux(struct GBALuminanceSource* lux) {
	UNUSED(lux);
}

static uint8_t _readLux(struct GBALuminanceSource* lux) {
	struct mGUIRunnerLux* runnerLux = (struct mGUIRunnerLux*) lux;
	int value = 0x16;
	if (runnerLux->luxLevel > 0) {
		value += GBA_LUX_LEVELS[runnerLux->luxLevel - 1];
	}
	return 0xFF - value;
}

static void _tryAutosave(struct mGUIRunner* runner) {
	int autosave = false;
	mCoreConfigGetIntValue(&runner->config, "autosave", &autosave);
	if (!autosave) {
		return;
	}

#ifdef DISABLE_THREADING
	mCoreSaveState(runner->core, 0, SAVESTATE_SAVEDATA | SAVESTATE_RTC | SAVESTATE_METADATA);
#else
	MutexLock(&runner->autosave.mutex);
	if (!runner->autosave.buffer) {
		runner->autosave.buffer = VFileMemChunk(NULL, 0);
	}
	runner->autosave.core = runner->core;
	mCoreSaveStateNamed(runner->core, runner->autosave.buffer, SAVESTATE_SAVEDATA | SAVESTATE_RTC | SAVESTATE_METADATA);
	runner->autosave.pending = true;
	ConditionWake(&runner->autosave.cond);
	MutexUnlock(&runner->autosave.mutex);
#endif
}

void mGUIInit(struct mGUIRunner* runner, const char* port) {
	GUIInit(&runner->params);
	runner->port = port;
	runner->core = NULL;
	runner->luminanceSource.d.readLuminance = _readLux;
	runner->luminanceSource.d.sample = _updateLux;
	runner->luminanceSource.luxLevel = 0;
	runner->background.d.draw = _drawBackground;
	runner->background.p = runner;
	runner->fps = 0;
	runner->lastFpsCheck = 0;
	runner->totalDelta = 0;
	mCircleBufferInit(&runner->fpsBuffer, FPS_BUFFER_SIZE * sizeof(uint32_t));

	mInputMapInit(&runner->params.keyMap, &_mGUIKeyInfo);
	mCoreConfigInit(&runner->config, runner->port);
	// TODO: Do we need to load more defaults?
	mCoreConfigSetDefaultIntValue(&runner->config, "volume", 0x100);
	mCoreConfigSetDefaultValue(&runner->config, "idleOptimization", "detect");
	mCoreConfigSetDefaultIntValue(&runner->config, "autoload", true);
#ifdef DISABLE_THREADING
	mCoreConfigSetDefaultIntValue(&runner->config, "autosave", false);
#else
	mCoreConfigSetDefaultIntValue(&runner->config, "autosave", true);
#endif
	mCoreConfigSetDefaultIntValue(&runner->config, "showOSD", true);
	mCoreConfigLoad(&runner->config);
	mCoreConfigGetIntValue(&runner->config, "logLevel", &logger.logLevel);

	char path[PATH_MAX];
	mCoreConfigDirectory(path, PATH_MAX);
	strncat(path, PATH_SEP "log", PATH_MAX - strlen(path));
	logger.vf = VFileOpen(path, O_CREAT | O_WRONLY | O_APPEND);
	mLogSetDefaultLogger(&logger.d);

	const char* lastPath = mCoreConfigGetValue(&runner->config, "lastDirectory");
	if (lastPath) {
		struct VDir* dir = VDirOpen(lastPath);
		if (dir) {
			dir->close(dir);
			strncpy(runner->params.currentPath, lastPath, PATH_MAX - 1);
			runner->params.currentPath[PATH_MAX - 1] = '\0';
		}
	}

#ifndef DISABLE_THREADING
	if (!runner->autosave.running) {
		runner->autosave.pending = false;
		runner->autosave.running = true;
		runner->autosave.core = NULL;
		MutexInit(&runner->autosave.mutex);
		ConditionInit(&runner->autosave.cond);
		ThreadCreate(&runner->autosave.thread, mGUIAutosaveThread, &runner->autosave);
	}
#endif
}

void mGUIDeinit(struct mGUIRunner* runner) {
#ifndef DISABLE_THREADING
	MutexLock(&runner->autosave.mutex);
	runner->autosave.running = false;
	runner->autosave.pending = false;
	if (runner->autosave.buffer) {
		runner->autosave.buffer->close(runner->autosave.buffer);
		runner->autosave.buffer = NULL;
	}
	ConditionWake(&runner->autosave.cond);
	MutexUnlock(&runner->autosave.mutex);

	GS_XT("deinit: joining autosave thread");
	ThreadJoin(&runner->autosave.thread);
	GS_XT("deinit: autosave thread joined");

	ConditionDeinit(&runner->autosave.cond);
	MutexDeinit(&runner->autosave.mutex);
#endif

	if (runner->teardown) {
		runner->teardown(runner);
	}
	mCircleBufferDeinit(&runner->fpsBuffer);
	mInputMapDeinit(&runner->params.keyMap);
	mCoreConfigDeinit(&runner->config);
	if (logger.vf) {
		logger.vf->close(logger.vf);
		logger.vf = NULL;
	}
}

static void _log(struct mLogger* logger, int category, enum mLogLevel level, const char* format, va_list args) {
	struct mGUILogger* guiLogger = (struct mGUILogger*) logger;
	if (!guiLogger->vf) {
		return;
	}
	if (!(guiLogger->logLevel & level)) {
		return;
	}

	char log[256] = {0};
	vsnprintf(log, sizeof(log) - 1, format, args);
	char log2[256] = {0};
	size_t len = snprintf(log2, sizeof(log2) - 1, "%s: %s\n", mLogCategoryName(category), log);
	if (len >= sizeof(log2)) {
		len = sizeof(log2) - 1;
	}
	if (guiLogger->vf->write(guiLogger->vf, log2, len) < 0) {
		char path[PATH_MAX];
		mCoreConfigDirectory(path, PATH_MAX);
		strncat(path, PATH_SEP "log", PATH_MAX - strlen(path));
		guiLogger->vf->close(guiLogger->vf);
		guiLogger->vf = VFileOpen(path, O_CREAT | O_WRONLY | O_APPEND);
		if (guiLogger->vf->write(guiLogger->vf, log2, len) < 0) {
			guiLogger->vf->close(guiLogger->vf);
			guiLogger->vf = NULL;
		}
	}
#ifdef GEKKO
	puts(log2);
#endif
}

static void _updateLoading(size_t read, size_t size, void* context) {
	struct mGUIRunner* runner = context;
	runner->params.drawStart();
	if (runner->params.guiPrepare) {
		runner->params.guiPrepare();
	}
	GUIFontPrintf(runner->params.font, runner->params.width / 2, (GUIFontHeight(runner->params.font) + runner->params.height) / 2, GUI_ALIGN_HCENTER, 0xFFFFFFFF, "Loading...%i%%", 100 * read / size);
	if (runner->params.guiFinish) {
		runner->params.guiFinish();
	}
	runner->params.drawEnd();
}

uint32_t mGUIExtraKeys = 0;

#ifdef __3DS__
// Old 3DS (main.c, config gsAutoFrameskip): every frame drawn while the game
// keeps about full speed, every other one when it doesn't (the emulation
// runs every frame either way). Checked each 60 frames; while skipping,
// after 20 s at full speed every frame is tried again.
bool gsAutoFrameskip = false;
static int gsAutoSkip = -1;

static void _gsAutoFrameskipTick(bool fastForwarding) {
	extern void gsVideoSetFrameskip(int frameskip);
	static u64 windowStart;
	static int frames, good;
	u64 now = svcGetSystemTick();
	if (gsAutoSkip < 0) {
		gsAutoSkip = 0;
		gsVideoSetFrameskip(0);
		windowStart = now;
		frames = good = 0;
		return;
	}
	if (++frames < 60) {
		return;
	}
	float ms = (float) ((now - windowStart) / CPU_TICKS_PER_MSEC);
	windowStart = now;
	frames = 0;
	// A pause menu or fast forward in between says nothing about the speed.
	if (!fastForwarding && ms < 5000.0f) {
		if (ms > 60 * 1000.0f / 54.0f) {
			good = 0;
			gsAutoSkip = 1;
		} else if (gsAutoSkip && ++good >= 20) {
			good = 0;
			gsAutoSkip = 0;
		}
	}
	// Every window, as a config reload puts the configured frameskip back.
	gsVideoSetFrameskip(gsAutoSkip);
}
#endif

void mGUIRun(struct mGUIRunner* runner, const char* path) {
	struct mGUIBackground drawState = {
		.d = {
			.draw = _drawState
		},
		.p = runner,
		.image = 0,
		.screenshotId = 0
	};
	struct GUIMenu pauseMenu = {
		.title = "Game Paused",
		.index = 0,
		.background = &runner->background.d
	};
	struct GUIMenu stateSaveMenu = {
		.title = "Save state",
		.index = 0,
		.background = &drawState.d
	};
	struct GUIMenu stateLoadMenu = {
		.title = "Load state",
		.index = 0,
		.background = &drawState.d
	};
	GUIMenuItemListInit(&pauseMenu.items, 0);
	GUIMenuItemListInit(&stateSaveMenu.items, 9);
	GUIMenuItemListInit(&stateLoadMenu.items, 10);
	*GUIMenuItemListAppend(&pauseMenu.items) = (struct GUIMenuItem) { .title = "Unpause", .data = GUI_V_U(RUNNER_CONTINUE) };
	*GUIMenuItemListAppend(&pauseMenu.items) = (struct GUIMenuItem) { .title = "Save state", .submenu = &stateSaveMenu };
	*GUIMenuItemListAppend(&pauseMenu.items) = (struct GUIMenuItem) { .title = "Load state", .submenu = &stateLoadMenu };

	*GUIMenuItemListAppend(&stateSaveMenu.items) = (struct GUIMenuItem) { .title = "State 1", .data = GUI_V_U(RUNNER_SAVE_STATE | RUNNER_STATE(1)) };
	*GUIMenuItemListAppend(&stateSaveMenu.items) = (struct GUIMenuItem) { .title = "State 2", .data = GUI_V_U(RUNNER_SAVE_STATE | RUNNER_STATE(2)) };
	*GUIMenuItemListAppend(&stateSaveMenu.items) = (struct GUIMenuItem) { .title = "State 3", .data = GUI_V_U(RUNNER_SAVE_STATE | RUNNER_STATE(3)) };
	*GUIMenuItemListAppend(&stateSaveMenu.items) = (struct GUIMenuItem) { .title = "State 4", .data = GUI_V_U(RUNNER_SAVE_STATE | RUNNER_STATE(4)) };
	*GUIMenuItemListAppend(&stateSaveMenu.items) = (struct GUIMenuItem) { .title = "State 5", .data = GUI_V_U(RUNNER_SAVE_STATE | RUNNER_STATE(5)) };
	*GUIMenuItemListAppend(&stateSaveMenu.items) = (struct GUIMenuItem) { .title = "State 6", .data = GUI_V_U(RUNNER_SAVE_STATE | RUNNER_STATE(6)) };
	*GUIMenuItemListAppend(&stateSaveMenu.items) = (struct GUIMenuItem) { .title = "State 7", .data = GUI_V_U(RUNNER_SAVE_STATE | RUNNER_STATE(7)) };
	*GUIMenuItemListAppend(&stateSaveMenu.items) = (struct GUIMenuItem) { .title = "State 8", .data = GUI_V_U(RUNNER_SAVE_STATE | RUNNER_STATE(8)) };
	*GUIMenuItemListAppend(&stateSaveMenu.items) = (struct GUIMenuItem) { .title = "State 9", .data = GUI_V_U(RUNNER_SAVE_STATE | RUNNER_STATE(9)) };

	*GUIMenuItemListAppend(&stateLoadMenu.items) = (struct GUIMenuItem) { .title = "Autosave", .data = GUI_V_U(RUNNER_LOAD_STATE | RUNNER_STATE(0)) };
	*GUIMenuItemListAppend(&stateLoadMenu.items) = (struct GUIMenuItem) { .title = "State 1", .data = GUI_V_U(RUNNER_LOAD_STATE | RUNNER_STATE(1)) };
	*GUIMenuItemListAppend(&stateLoadMenu.items) = (struct GUIMenuItem) { .title = "State 2", .data = GUI_V_U(RUNNER_LOAD_STATE | RUNNER_STATE(2)) };
	*GUIMenuItemListAppend(&stateLoadMenu.items) = (struct GUIMenuItem) { .title = "State 3", .data = GUI_V_U(RUNNER_LOAD_STATE | RUNNER_STATE(3)) };
	*GUIMenuItemListAppend(&stateLoadMenu.items) = (struct GUIMenuItem) { .title = "State 4", .data = GUI_V_U(RUNNER_LOAD_STATE | RUNNER_STATE(4)) };
	*GUIMenuItemListAppend(&stateLoadMenu.items) = (struct GUIMenuItem) { .title = "State 5", .data = GUI_V_U(RUNNER_LOAD_STATE | RUNNER_STATE(5)) };
	*GUIMenuItemListAppend(&stateLoadMenu.items) = (struct GUIMenuItem) { .title = "State 6", .data = GUI_V_U(RUNNER_LOAD_STATE | RUNNER_STATE(6)) };
	*GUIMenuItemListAppend(&stateLoadMenu.items) = (struct GUIMenuItem) { .title = "State 7", .data = GUI_V_U(RUNNER_LOAD_STATE | RUNNER_STATE(7)) };
	*GUIMenuItemListAppend(&stateLoadMenu.items) = (struct GUIMenuItem) { .title = "State 8", .data = GUI_V_U(RUNNER_LOAD_STATE | RUNNER_STATE(8)) };
	*GUIMenuItemListAppend(&stateLoadMenu.items) = (struct GUIMenuItem) { .title = "State 9", .data = GUI_V_U(RUNNER_LOAD_STATE | RUNNER_STATE(9)) };

	*GUIMenuItemListAppend(&pauseMenu.items) = (struct GUIMenuItem) { .title = "Take screenshot", .data = GUI_V_U(RUNNER_SCREENSHOT) };
	if (runner->params.getText) {
		*GUIMenuItemListAppend(&pauseMenu.items) = (struct GUIMenuItem) { .title = "Cheats", .data = GUI_V_U(RUNNER_CHEATS) };
	}
	*GUIMenuItemListAppend(&pauseMenu.items) = (struct GUIMenuItem) { .title = "Configure", .data = GUI_V_U(RUNNER_CONFIG) };
	*GUIMenuItemListAppend(&pauseMenu.items) = (struct GUIMenuItem) { .title = "Reset game", .data = GUI_V_U(RUNNER_RESET) };
	*GUIMenuItemListAppend(&pauseMenu.items) = (struct GUIMenuItem) { .title = "Exit game", .data = GUI_V_U(RUNNER_EXIT) };

	runner->params.drawStart();
	if (runner->params.guiPrepare) {
		runner->params.guiPrepare();
	}
	GUIFontPrint(runner->params.font, runner->params.width / 2, (GUIFontHeight(runner->params.font) + runner->params.height) / 2, GUI_ALIGN_HCENTER, 0xFFFFFFFF, "Loading...");
	if (runner->params.guiFinish) {
		runner->params.guiFinish();
	}
	runner->params.drawEnd();

	bool found = false;
	mLOG(GUI_RUNNER, INFO, "Attempting to load %s", path);
	runner->core = mCoreFind(path);
	if (runner->core) {
		mLOG(GUI_RUNNER, INFO, "Found core");
		runner->core->init(runner->core);
		mCoreInitConfig(runner->core, runner->port);
		mInputMapInit(&runner->core->inputMap, &GBAInputInfo);

		struct VFile* rom = mDirectorySetOpenPath(&runner->core->dirs, path, runner->core->isROM);
		if (runner->setFrameLimiter) {
			runner->setFrameLimiter(runner, false);
		}
		found = mCorePreloadVFCB(runner->core, rom, _updateLoading, runner);
		if (runner->setFrameLimiter) {
			runner->setFrameLimiter(runner, true);
		}

#ifdef FIXED_ROM_BUFFER
		extern size_t romBufferSize;
		if (!found && rom && (size_t) rom->size(rom) > romBufferSize) {
			found = runner->core->loadROM(runner->core, rom);
		}
#endif
		if (!found) {
			if (rom) {
				rom->close(rom);
			}
			mLOG(GUI_RUNNER, WARN, "Failed to load %s!", path);
			mCoreConfigDeinit(&runner->core->config);
			runner->core->deinit(runner->core);
		}
	}

	if (!found) {
		mLOG(GUI_RUNNER, WARN, "Failed to find core for %s!", path);
		GUIShowMessageBox(&runner->params, GUI_MESSAGE_BOX_OK, 240, "Load failed!");
		return;
	}
	if (runner->core->platform(runner->core) == mPLATFORM_GBA) {
		runner->core->setPeripheral(runner->core, mPERIPH_GBA_LUMINANCE, &runner->luminanceSource.d);
	}
	mLOG(GUI_RUNNER, DEBUG, "Loading config...");
	mCoreLoadForeignConfig(runner->core, &runner->config);

	mLOG(GUI_RUNNER, DEBUG, "Loading save...");
	mCoreAutoloadSave(runner->core);
	mCoreAutoloadCheats(runner->core);
	mCoreAutoloadPatch(runner->core);
	if (runner->setup) {
		mLOG(GUI_RUNNER, DEBUG, "Setting up runner...");
		runner->setup(runner);
	}
	if (runner->config.port && runner->keySources) {
		mGUILoadInputMaps(runner);
	}
	mLOG(GUI_RUNNER, DEBUG, "Reseting...");
	runner->core->reset(runner->core);
	mLOG(GUI_RUNNER, DEBUG, "Reset!");


	int autoload = false;
	mCoreConfigGetIntValue(&runner->config, "autoload", &autoload);
	if (autoload) {
		mCoreLoadState(runner->core, 0, SAVESTATE_SCREENSHOT | SAVESTATE_RTC);
	}

	int showOSD = true;
	mCoreConfigGetIntValue(&runner->config, "showOSD", &showOSD);

	int drawFps = false;
	mCoreConfigGetIntValue(&runner->config, "fpsCounter", &drawFps);

	int mute = false;
	mCoreConfigGetIntValue(&runner->config, "mute", &mute);

	int fastForwardMute = false;
	mCoreConfigGetIntValue(&runner->config, "fastForwardMute", &fastForwardMute);

	bool running = true;

#ifndef DISABLE_THREADING
	MutexLock(&runner->autosave.mutex);
	runner->autosave.core = runner->core;
	MutexUnlock(&runner->autosave.mutex);
#endif

	if (runner->gameLoaded) {
		runner->gameLoaded(runner);
	}
	mLOG(GUI_RUNNER, INFO, "Game starting");
	runner->fps = 0;
#ifdef __3DS__
	gsAutoSkip = -1;
#endif
	bool fastForward = false;
	while (running) {
		mCircleBufferClear(&runner->fpsBuffer);
		runner->totalDelta = 0;
		struct timeval tv;
		gettimeofday(&tv, 0);
		runner->lastFpsCheck = 1000000LL * tv.tv_sec + tv.tv_usec;

		int frame = 0;
		while (running) {
#if defined(__3DS__) && defined(GS_DIAGNOSTICS)
			// Investigation: aptMainLoop() (via runner->running below) and
			// GUIPollInput/hidScanInput happen at the very TOP of each
			// iteration, BEFORE gsCoreMs's own timing starts -- completely
			// uncovered by any of the cpu/render/draw/fl/post timers. Real
			// data showed frames with totally normal measured totals (~17ms)
			// but real frame times of ~57ms during sustained slow stretches,
			// with autosave/frame-limiter/post-draw all ruled out -- this is
			// the one remaining untimed span each iteration.
			u64 _topT0 = svcGetSystemTick();
#endif
#if defined(__3DS__) && defined(GS_PERF_LOG)
			gsFtFrameTop();
#endif
			if (runner->running) {
				running = runner->running(runner);
				if (!running) {
					break;
				}
			}
			uint32_t guiKeys;
			uint32_t heldKeys;
			GUIPollInput(&runner->params, &guiKeys, &heldKeys);
#if defined(__3DS__) && defined(GS_DIAGNOSTICS)
			gsTopOfLoopMs = (float) ((svcGetSystemTick() - _topT0) / CPU_TICKS_PER_MSEC);
#endif
			if (guiKeys & (1 << GUI_INPUT_CANCEL)) {
				break;
			}
			if (guiKeys & (1 << mGUI_INPUT_INCREASE_BRIGHTNESS)) {
				if (runner->luminanceSource.luxLevel < 10) {
					++runner->luminanceSource.luxLevel;
				}
			}
			if (guiKeys & (1 << mGUI_INPUT_DECREASE_BRIGHTNESS)) {
				if (runner->luminanceSource.luxLevel > 0) {
					--runner->luminanceSource.luxLevel;
				}
			}
			if (guiKeys & (1 << mGUI_INPUT_SCREEN_MODE) && runner->incrementScreenMode) {
				runner->incrementScreenMode(runner);
			}
			if (guiKeys & (1 << mGUI_INPUT_SCREENSHOT)) {
				mCoreTakeScreenshot(runner->core);
			}
			bool muteTogglePressed = guiKeys & (1 << mGUI_INPUT_MUTE_TOGGLE);
			if (muteTogglePressed) {
				mute = !mute;
				mCoreConfigSetUIntValue(&runner->config, "mute", mute);
				runner->core->reloadConfigOption(runner->core, "mute", &runner->config);
			}
			if (guiKeys & (1 << mGUI_INPUT_FAST_FORWARD_TOGGLE)) {
				fastForward = !fastForward;
			}
			bool fastForwarding = fastForward || (heldKeys & (1 << mGUI_INPUT_FAST_FORWARD_HELD));
			if (runner->setFrameLimiter) {
				if (fastForwarding) {
					if (fastForwardMute && !mute && !muteTogglePressed) {
						mCoreConfigSetUIntValue(&runner->core->config, "mute", fastForwardMute);
						runner->core->reloadConfigOption(runner->core, "mute", NULL);
					}

					runner->setFrameLimiter(runner, false);
				} else {
					runner->setFrameLimiter(runner, true);

					if (fastForwardMute && !mute && !muteTogglePressed) {
						mCoreConfigSetUIntValue(&runner->core->config, "mute", !fastForwardMute);
						runner->core->reloadConfigOption(runner->core, "mute", NULL);
					}
				}
			}
			uint16_t keys = runner->pollGameInput(runner);
#if defined(__3DS__) && (defined(GS_DIAGNOSTICS) || defined(GS_PERF_LOG))
			extern uint16_t gsDeterminismKeys(uint16_t keys);
			keys = gsDeterminismKeys(keys);
#endif
			mGUIExtraKeys = 0;
			if (runner->prepareForFrame) {
				runner->prepareForFrame(runner);
			}
			runner->core->setKeys(runner->core, keys | mGUIExtraKeys);
#ifdef __3DS__
			{
#ifdef GS_DIAGNOSTICS
				gsRenderAccumMs = 0;
				gsDecompAccumMs = 0;
				gsAudioAccumMs = 0;
				gsDmaAccumMs = 0;
				{
					int _dk;
					for (_dk = 0; _dk < 16; ++_dk) { gsDmaDestRegionCount[_dk] = 0; }
					for (_dk = 0; _dk < 4; ++_dk) { gsDmaTimingCount[_dk] = 0; gsDmaChannelCount[_dk] = 0; }
				}
#endif
				u64 _t0 = svcGetSystemTick();
#ifdef GS_PERF_LOG
				extern volatile int gsHostFront;
				gsHostFront = 0;
				gsPmuBefore();
				gsFtLap(GS_FT_TOP);
#endif
				runner->core->runFrame(runner->core);
#ifdef GS_PERF_LOG
				gsFtLap(GS_FT_CORE);
				gsPmuAfter();
				gsHostFront = 1;
#endif
				u64 _t1 = svcGetSystemTick();
				// Always measured (not just under GS_DIAGNOSTICS): gsCoreMs
				// drives gsLastFrameWasSlow below, which gates the real
				// Golden Sun audio HLE jump.
				gsCoreMs = (float) ((_t1 - _t0) / CPU_TICKS_PER_MSEC);
				if (gsAutoFrameskip) {
					_gsAutoFrameskipTick(fastForwarding);
				}
#ifdef GS_HOST_TIME
				gsCoreMs = gsHtFrameSplit(gsCoreMs);
				{
					extern bool gsDeterminismActive(void);
					extern bool gsDeterminismInBattle(void);
					if (gsDeterminismActive()) {
						int p = gsDeterminismInBattle() ? 1 : 0;
						gsHtAdd(&gsDetHt[p]);
						++gsDetHtN[p];
					}
				}
#endif
				// NOTE: gsRenderMs/gsDecompMs/gsAudioMs/gsDmaMs are only
				// actually populated from their real accumulators under
				// full GS_DIAGNOSTICS (those accumulators -- gsRenderAccumMs
				// etc. -- are themselves only DEFINED, not just measured,
				// behind GS_DIAGNOSTICS in video-software.c/audio.c/
				// bios.c/dma.c). Under GS_PERF_LOG alone they stay at their
				// 0-initialized value, so perf_history.log's fps/cpu columns
				// (the ones this A/B test actually needs) still work without
				// pulling in those other files' own diagnostics.
#ifdef GS_DIAGNOSTICS
				gsRenderMs = gsRenderAccumMs;
				gsDecompMs = gsDecompAccumMs;
				gsAudioMs = gsAudioAccumMs;
				gsDmaMs = gsDmaAccumMs;
				{
					int _dk;
					for (_dk = 0; _dk < 16; ++_dk) { gsDmaDestRegionCountLast[_dk] = gsDmaDestRegionCount[_dk]; }
					for (_dk = 0; _dk < 4; ++_dk) {
						gsDmaTimingCountLast[_dk] = gsDmaTimingCount[_dk];
						gsDmaChannelCountLast[_dk] = gsDmaChannelCount[_dk];
					}
				}
#endif
			}
#else
			runner->core->runFrame(runner->core);
#endif
#if defined(__3DS__) && (defined(GS_DIAGNOSTICS) || defined(GS_PERF_LOG))
			extern void gsDeterminismFrame(void);
			gsDeterminismFrame();
#ifdef GS_PERF_LOG
			{
				extern int gsDeterminismSaveSlot(void);
				int saveSlot = gsDeterminismSaveSlot();
				if (saveSlot > 0) {
					mCoreSaveState(runner->core, saveSlot, SAVESTATE_SCREENSHOT | SAVESTATE_SAVEDATA | SAVESTATE_RTC | SAVESTATE_METADATA);
				}
			}
#endif
#endif
#if defined(__3DS__) && defined(GS_PERF_LOG)
			gsFtLap(GS_FT_DET);
			{
				extern bool gsDeterminismActive(void);
				extern bool gsDeterminismInBattle(void);
				if (gsDeterminismActive()) {
					gsFtPhase = gsDeterminismInBattle() ? 1 : 0;
				}
				// hostprof.on "m" / "b" samples only map / battle frames.
				extern volatile int gsHostPhase;
				gsHostPhase = gsFtPhase;
			}
#endif
			if (runner->drawFrame) {
				runner->params.drawStart();
#ifdef __3DS__
				{
#ifdef GS_PERF_LOG
					gsFtLap(GS_FT_DSTART);
#endif
#if defined(GS_DIAGNOSTICS) || defined(GS_PERF_LOG)
					u64 _t2 = svcGetSystemTick();
#endif
					runner->drawFrame(runner, false);
#ifdef GS_PERF_LOG
					gsFtLap(GS_FT_DRAW);
#endif
#if defined(GS_DIAGNOSTICS) || defined(GS_PERF_LOG)
					u64 _t3 = svcGetSystemTick();
					gsDrawMs = (float) ((_t3 - _t2) / CPU_TICKS_PER_MSEC);
					gsHistoryPush(runner->fps, gsCoreMs - gsRenderMs, gsRenderMs, gsDrawMs, gsDecompMs, gsFrameLimiterMs, gsPostDrawMs, gsTopOfLoopMs, gsAudioMs, gsDmaMs);
#ifdef GS_PERF_LOG
					// train.on: the slow frames' profile during normal play (gs_hostprof.c).
					extern void gsTrainFrame(struct ARMCore* cpu, float ms);
					gsTrainFrame((struct ARMCore*) runner->core->cpu, gsCoreMs - gsRenderMs);
#endif
					gsBattleReport(runner->core, gsCoreMs - gsRenderMs, gsDrawMs, gsAudioMs, gsDmaMs, gsDecompMs);
					if (gsDetJustEnded) {
						gsDetJustEnded = false;
						gsDumpDetRun();
						// repeat.on: how many more runs of the same state to
						// chain on their own (one load for a whole A/B session).
						FILE* rep = fopen("sdmc:/3ds/mgba/repeat.on", "r+");
						if (rep) {
							int left = 0;
							if (fscanf(rep, "%d", &left) == 1 && left > 0) {
								rewind(rep);
								fprintf(rep, "%-4d", left - 1);
								fclose(rep);
								extern int gsDeterminismSlot(void);
								extern void gsDeterminismStart(int slot);
								int slot = gsDeterminismSlot();
								if (mCoreLoadState(runner->core, slot, SAVESTATE_SCREENSHOT | SAVESTATE_RTC)) {
									gsDeterminismStart(slot);
								}
							} else {
								fclose(rep);
							}
						}
					}
#endif
					// PC histogram sampling (in video.c's _startHblank) only
					// counts while this is true, so it reflects slow stretches
					// specifically instead of the whole play session. NOT
					// diagnostic-only: also gates the real audio HLE jump
					// (gsEntryWatch in video.c), so this stays outside
					// GS_DIAGNOSTICS.
#if defined(GS_DIAGNOSTICS) || defined(GS_PERF_LOG)
					extern bool gsDeterminismActive(void);
					gsLastFrameWasSlow = !gsDeterminismActive() && gsCoreMs > 18.0f;
#else
					gsLastFrameWasSlow = gsCoreMs > 18.0f;
#endif
#if defined(MGBA_PGO_GENERATE) || defined(GS_PERF_LOG)
					{
						// The scripted scene of pgo_play.txt, if any (main.c).
						extern void gsPgoFrame(struct mGUIRunner* runner);
						gsPgoFrame(runner);
					}
#endif

#if defined(GS_DIAGNOSTICS) || defined(GS_PERF_LOG)
					// Periodic diagnostic dump (every ~10s at 60fps), in
					// addition to the clean-exit dump: lets Azahar testing
					// (where driving mGBA's own pause-menu "Exit game" via
					// simulated input hasn't been reliably automated yet)
					// just run for a bit and get a fresh dump without
					// needing any menu interaction at all, real hardware
					// included. Under GS_PERF_LOG alone (no GS_DIAGNOSTICS),
					// only the lightweight fps/timing history dumps -- the
					// heavier PC histogram / shadow-validation dumps stay
					// GS_DIAGNOSTICS-only, see gsDumpHistory's own comment
					// for why this split exists (A/B testing a real-jump
					// flag's actual fps impact without the audio mixer
					// diagnostics' own SD I/O confounding the measurement).
					extern void gsDumpHistory(void);
					extern bool gsShadowDiagnosticsEnabled;
					if (gsShadowDiagnosticsEnabled) {
						static int gsPeriodicDumpCounter = 0;
						// Matches GS_HISTORY_SIZE so consecutive dumps don't overlap:
						// each SD write stalls the frame (an audible audio dropout on
						// real hardware), so do it as rarely as the window allows.
						if (++gsPeriodicDumpCounter >= GS_HISTORY_SIZE) {
							gsPeriodicDumpCounter = 0;
							gsDumpHistory();
#ifdef GS_DIAGNOSTICS
							extern void gsDumpPcHistogram(void);
							extern void gsShadowDump(void);
							gsDumpPcHistogram();
							gsShadowDump();
#endif
						}
					}
#endif
				}
#else
				runner->drawFrame(runner, false);
#endif
#if defined(__3DS__) && defined(GS_DIAGNOSTICS)
				u64 _t4 = svcGetSystemTick();
#endif
#if defined(__3DS__) && defined(GS_PERF_LOG)
				gsFtLap(GS_FT_POST);
#endif
				if (showOSD || drawFps) {
					if (runner->params.guiPrepare) {
						runner->params.guiPrepare();
					}
					if (drawFps) {
						GUIFontPrintf(runner->params.font, 0, GUIFontHeight(runner->params.font), GUI_ALIGN_LEFT, 0x7FFFFFFF, "%.2f fps", runner->fps);
#if defined(__3DS__) && defined(GS_DIAGNOSTICS)
						GUIFontPrintf(runner->params.font, 0, GUIFontHeight(runner->params.font) * 2, GUI_ALIGN_LEFT, 0x7FFFFFFF, "cpu %.2fms render %.2fms draw %.2fms fl %.2fms post %.2fms top %.2fms", gsCoreMs - gsRenderMs, gsRenderMs, gsDrawMs, gsFrameLimiterMs, gsPostDrawMs, gsTopOfLoopMs);
						// audio/dma are sub-components already counted inside
						// "cpu" above (not additive on top of it) -- shown
						// separately just to see how much of "cpu" they
						// explain vs. the unaccounted ARM-interpreter/game-logic
						// remainder (cpu - audio - dma - decomp).
						GUIFontPrintf(runner->params.font, 0, GUIFontHeight(runner->params.font) * 3, GUI_ALIGN_LEFT, 0x7FFFFFFF, "  of which: audio %.2fms dma %.2fms decomp %.2fms", gsAudioMs, gsDmaMs, gsDecompMs);
						extern float gsSpriteConvMs;
						extern float gsStereoMs;
						if (gsStereoMs > 0) {
							GUIFontPrintf(runner->params.font, 0, GUIFontHeight(runner->params.font) * 4, GUI_ALIGN_LEFT, 0x7FFFFFFF, "3d spriteConv %.2fms stereoBlock %.2fms", gsSpriteConvMs, gsStereoMs);
						}
						// DMA breakdown investigation: region = BASE_OFFSET-shifted dest
						// address (2=EWRAM 3=IWRAM 4=IO 5=PALETTE 6=VRAM 7=OAM), timing =
						// GBA DMA start-timing mode (immediate/vblank/hblank/special),
						// channel = DMA0-3. Each count is "calls to GBADMAService this
						// frame" which (since it services exactly one transfer unit per
						// call) equals total words/halfwords moved there this frame.
						GUIFontPrintf(runner->params.font, 0, GUIFontHeight(runner->params.font) * 5, GUI_ALIGN_LEFT, 0x7FFFFFFF,
							"dma ewram=%u iwram=%u io=%u pal=%u vram=%u oam=%u",
							gsDmaDestRegionCountLast[2], gsDmaDestRegionCountLast[3], gsDmaDestRegionCountLast[4],
							gsDmaDestRegionCountLast[5], gsDmaDestRegionCountLast[6], gsDmaDestRegionCountLast[7]);
						GUIFontPrintf(runner->params.font, 0, GUIFontHeight(runner->params.font) * 6, GUI_ALIGN_LEFT, 0x7FFFFFFF,
							"  timing[im/vb/hb/sp]=%u/%u/%u/%u ch[0-3]=%u/%u/%u/%u",
							gsDmaTimingCountLast[0], gsDmaTimingCountLast[1], gsDmaTimingCountLast[2], gsDmaTimingCountLast[3],
							gsDmaChannelCountLast[0], gsDmaChannelCountLast[1], gsDmaChannelCountLast[2], gsDmaChannelCountLast[3]);
#endif
					}
					if (showOSD) {
						unsigned origin = runner->params.width - GUIFontHeight(runner->params.font) / 2;
						unsigned w;
						if (fastForward || (heldKeys & (1 << mGUI_INPUT_FAST_FORWARD_HELD))) {
							GUIFontDrawIcon(runner->params.font, origin, GUIFontHeight(runner->params.font) / 2, GUI_ALIGN_RIGHT, 0, 0x7FFFFFFF, GUI_ICON_STATUS_FAST_FORWARD);
							GUIFontIconMetrics(runner->params.font, GUI_ICON_STATUS_FAST_FORWARD, &w, NULL);
							origin -= w + GUIFontHeight(runner->params.font) / 2;
						}
						if (runner->core->opts.mute) {
							GUIFontDrawIcon(runner->params.font, origin, GUIFontHeight(runner->params.font) / 2, GUI_ALIGN_RIGHT, 0, 0x7FFFFFFF, GUI_ICON_STATUS_MUTE);
							GUIFontIconMetrics(runner->params.font, GUI_ICON_STATUS_MUTE, &w, NULL);
							origin -= w + GUIFontHeight(runner->params.font) / 2;
						}
					}
					if (runner->params.guiFinish) {
						runner->params.guiFinish();
					}
				}
				runner->params.drawEnd();
#if defined(__3DS__) && defined(GS_PERF_LOG)
				gsFtLap(GS_FT_DEND);
#endif
#if defined(__3DS__) && defined(GS_DIAGNOSTICS)
				gsPostDrawMs = (float) ((svcGetSystemTick() - _t4) / CPU_TICKS_PER_MSEC);
#endif

				++frame;
				if (frame % FPS_GRANULARITY == 0) {
					if (drawFps) {
						struct timeval tv;
						gettimeofday(&tv, 0);
						uint64_t t = 1000000LL * tv.tv_sec + tv.tv_usec;
						uint64_t delta = t - runner->lastFpsCheck;
						runner->lastFpsCheck = t;
						if (delta > 0x7FFFFFFFLL) {
							mCircleBufferClear(&runner->fpsBuffer);
							runner->fps = 0;
						}
						if (mCircleBufferSize(&runner->fpsBuffer) == mCircleBufferCapacity(&runner->fpsBuffer)) {
							int32_t last;
							mCircleBufferRead32(&runner->fpsBuffer, &last);
							runner->totalDelta -= last;
						}
						mCircleBufferWrite32(&runner->fpsBuffer, delta);
						runner->totalDelta += delta;
						runner->fps = (mCircleBufferSize(&runner->fpsBuffer) * FPS_GRANULARITY * 1000000.0f) / (runner->totalDelta * sizeof(uint32_t));
					}
				}
#ifdef __3DS__
				// No periodic autosave on 3DS: writing the ~460 KB state to the
				// SD from the core-1 thread stalls the next frame by 50-180 ms
				// every 10 s (battle_perf.log). It is written when the pause menu
				// opens and on exit instead.
				if (false) {
#else
				if (frame % (AUTOSAVE_GRANULARITY * (fastForwarding ? 2 : 1)) == 0) {
#endif
#if defined(__3DS__) && defined(GS_DIAGNOSTICS)
					u64 _asT0 = svcGetSystemTick();
#endif
					_tryAutosave(runner);
#if defined(__3DS__) && defined(GS_DIAGNOSTICS)
					float _asMs = (float) ((svcGetSystemTick() - _asT0) / CPU_TICKS_PER_MSEC);
					if (_asMs > 1.0f) {
						FILE* af = fopen("sdmc:/3ds/mgba/autosave_timing.log", "a");
						if (af) {
							fprintf(af, "frame=%d autosaveMs=%.2f\n", frame, _asMs);
							fclose(af);
						}
					}
#endif
				}
				if (frame == FPS_GRANULARITY * AUTOSAVE_GRANULARITY) {
					frame = 0;
				}
			}
		}
		if (!running) {
			break;
		}

		if (runner->paused) {
			runner->paused(runner);
		}
		if (runner->setFrameLimiter) {
			runner->setFrameLimiter(runner, true);
		}

#ifdef __3DS__
		// The emulation is paused here, so the autosave's SD write can't
		// stall a game frame (see the main loop).
		_tryAutosave(runner);
#endif
		GUIInvalidateKeys(&runner->params);
		uint32_t keys = 0xFFFFFFFF; // Huge hack to avoid an extra variable!
		struct GUIMenuItem* item;
		enum GUIMenuExitReason reason = GUIShowMenu(&runner->params, &pauseMenu, &item);
		if (reason == GUI_MENU_EXIT_ACCEPT && item->data.type == GUI_VARIANT_UNSIGNED) {
			switch (item->data.v.u & RUNNER_COMMAND_MASK) {
			case RUNNER_EXIT:
				running = false;
				keys = 0;
				break;
			case RUNNER_RESET:
				runner->core->reset(runner->core);
				break;
			case RUNNER_SAVE_STATE:
				// If we are saving state, then the screenshot stored for the state previously should no longer be considered up-to-date.
				// Therefore, mark it as stale so that at draw time we load the new save state's screenshot.
				((struct mGUIBackground*) stateSaveMenu.background)->screenshotId |= SCREENSHOT_INVALID;
				mCoreSaveState(runner->core, item->data.v.u >> 16, SAVESTATE_SCREENSHOT | SAVESTATE_SAVEDATA | SAVESTATE_RTC | SAVESTATE_METADATA);
				break;
			case RUNNER_LOAD_STATE:
#if defined(__3DS__) && (defined(GS_DIAGNOSTICS) || defined(GS_PERF_LOG))
				// Only a state that actually loaded starts a determinism check.
				if (mCoreLoadState(runner->core, item->data.v.u >> 16, SAVESTATE_SCREENSHOT | SAVESTATE_RTC)) {
					extern void gsDeterminismStart(int slot);
					gsDeterminismStart(item->data.v.u >> 16);
				}
#else
				mCoreLoadState(runner->core, item->data.v.u >> 16, SAVESTATE_SCREENSHOT | SAVESTATE_RTC);
#endif
				break;
			case RUNNER_SCREENSHOT:
				mCoreTakeScreenshot(runner->core);
				break;
			case RUNNER_CONFIG:
				mGUIShowConfig(runner, runner->configExtra, runner->nConfigExtra);
				break;
			case RUNNER_CHEATS:
				mGUIShowCheats(runner);
				break;
			case RUNNER_CONTINUE:
				break;
			}
		}
		int frames = 0;
		GUIPollInput(&runner->params, 0, &keys);
		while (keys && frames < 30) {
#ifdef __3DS__
			if (!frames) {
#endif
				runner->params.drawStart();
				runner->drawFrame(runner, true);
				runner->params.drawEnd();
#ifdef __3DS__
			} else {
				// XXX: Why does this fix #1294?
				usleep(15000);
			}
#endif
			++frames;
			GUIPollInput(&runner->params, 0, &keys);
		}
		if (runner->unpaused) {
			runner->unpaused(runner);
		}
		mCoreConfigGetIntValue(&runner->config, "fpsCounter", &drawFps);
		mCoreConfigGetIntValue(&runner->config, "showOSD", &showOSD);
		mCoreConfigGetIntValue(&runner->config, "mute", &mute);
		mCoreConfigGetIntValue(&runner->config, "fastForwardMute", &fastForwardMute);
		runner->core->reloadConfigOption(runner->core, "threadedVideo.flushScanline", &runner->config);
#ifdef M_CORE_GB
		if (runner->core->platform(runner->core) == mPLATFORM_GB) {
			runner->core->reloadConfigOption(runner->core, "gb.pal", &runner->config);
		}
#endif
	}
	mLOG(GUI_RUNNER, DEBUG, "Shutting down...");
	GS_XT("run: loop left");
	if (runner->gameUnloaded) {
		runner->gameUnloaded(runner);
	}
	GS_XT("run: gameUnloaded done");
#ifndef DISABLE_THREADING
	MutexLock(&runner->autosave.mutex);
	runner->autosave.core = NULL;
	MutexUnlock(&runner->autosave.mutex);
#endif

	int autosave = false;
	mCoreConfigGetIntValue(&runner->config, "autosave", &autosave);
	if (autosave) {
		mCoreSaveState(runner->core, 0, SAVESTATE_SAVEDATA | SAVESTATE_RTC | SAVESTATE_METADATA);
	}
	GS_XT("run: exit state saved");

	mLOG(GUI_RUNNER, DEBUG, "Unloading game...");
	runner->core->unloadROM(runner->core);
	GS_XT("run: ROM unloaded");
	drawState.screenshotId = 0;
	if (drawState.image) {
		mappedMemoryFree(drawState.image, drawState.imageSize);
	}

	if (runner->config.port) {
		mLOG(GUI_RUNNER, DEBUG, "Saving key sources...");
		if (runner->keySources) {
			size_t i;
			for (i = 0; runner->keySources[i].id; ++i) {
				mInputMapSave(&runner->core->inputMap, runner->keySources[i].id, mCoreConfigGetInput(&runner->config));
				mInputMapSave(&runner->params.keyMap, runner->keySources[i].id, mCoreConfigGetInput(&runner->config));
			}
		}
		mCoreConfigSave(&runner->config);
	}
	mInputMapDeinit(&runner->core->inputMap);
	GS_XT("run: config saved");
	mLOG(GUI_RUNNER, DEBUG, "Deinitializing core...");
	mCoreConfigDeinit(&runner->core->config);
	runner->core->deinit(runner->core);
	runner->core = NULL;
	GS_XT("run: core deinit done");

	GUIMenuItemListDeinit(&pauseMenu.items);
	GUIMenuItemListDeinit(&stateSaveMenu.items);
	GUIMenuItemListDeinit(&stateLoadMenu.items);
	mLOG(GUI_RUNNER, INFO, "Game stopped!");
}

void mGUIRunloop(struct mGUIRunner* runner) {
	if (runner->keySources) {
		mGUILoadInputMaps(runner);
	}
	while (!runner->running || runner->running(runner)) {
		char path[PATH_MAX];
		const char* preselect = mCoreConfigGetValue(&runner->config, "lastGame");
		if (preselect) {
			preselect = strrchr(preselect, '/');
		}
		if (preselect) {
			++preselect;
		}
		if (!GUISelectFile(&runner->params, path, sizeof(path), _testExtensions, NULL, preselect)) {
			break;
		}
		mCoreConfigSetValue(&runner->config, "lastDirectory", runner->params.currentPath);
		mCoreConfigSetValue(&runner->config, "lastGame", path);
		mCoreConfigSave(&runner->config);
		mGUIRun(runner, path);
	}
	GS_XT("runloop: left");
}

void mGUILoadInputMaps(struct mGUIRunner* runner) {
	mLOG(GUI_RUNNER, DEBUG, "Loading key sources for %s...", runner->config.port);
	size_t i;
	for (i = 0; runner->keySources[i].id; ++i) {
		mInputMapLoad(&runner->params.keyMap, runner->keySources[i].id, mCoreConfigGetInput(&runner->config));
		if (runner->core) {
			mInputMapLoad(&runner->core->inputMap, runner->keySources[i].id, mCoreConfigGetInput(&runner->config));
		}
	}
}

#if defined(__3DS__) || defined(PSP2)
bool mGUIGetRom(struct mGUIRunner* runner, char* out, size_t outLength) {
#ifdef PSP2
	int fd = open("app0:/filename", O_RDONLY);
	strcpy(out, "app0:/");
#elif defined(__3DS__)
	int fd = open("romfs:/filename", O_RDONLY);
	strcpy(out, "romfs:/");
#endif
	if (fd < 0) {
		return false;
	}
	size_t len = strlen(out);
	ssize_t size = read(fd, out + len, outLength - len);
	if (size > 0 && out[len + size - 1] == '\n') {
		out[len + size - 1] = '\0';
	}
	close(fd);
	if (size <= 0) {
		return false;
	}
	char basedir[64];
	mCoreConfigDirectory(basedir, sizeof(basedir));
	strlcat(basedir, "/forwarders", sizeof(basedir));
#ifdef PSP2
	sceIoMkdir(basedir, 0777);
#elif defined(__3DS__)
	FSUSER_CreateDirectory(sdmcArchive, fsMakePath(PATH_ASCII, basedir), 0);
#endif

	mCoreConfigSetValue(&runner->config, "savegamePath", basedir);
	mCoreConfigSetValue(&runner->config, "savestatePath", basedir);
	mCoreConfigSetValue(&runner->config, "screenshotPath", basedir);
	mCoreConfigSetValue(&runner->config, "cheatsPath", basedir);
	return true;
}
#endif

#ifndef DISABLE_THREADING
THREAD_ENTRY mGUIAutosaveThread(void* context) {
	struct mGUIAutosaveContext* autosave = context;
	MutexLock(&autosave->mutex);
	while (autosave->running) {
		ConditionWait(&autosave->cond, &autosave->mutex);
		if (!autosave->running) {
			break;
		}
		if (!autosave->core || !autosave->pending || !autosave->buffer) {
			continue;
		}
		struct VFile* vf = mCoreGetState(autosave->core, 0, true);
		if (!vf) {
			continue;
		}
		void* mem = autosave->buffer->map(autosave->buffer, autosave->buffer->size(autosave->buffer), MAP_READ);
		vf->write(vf, mem, autosave->buffer->size(autosave->buffer));
		autosave->buffer->unmap(autosave->buffer, mem, autosave->buffer->size(autosave->buffer));
		vf->close(vf);
		autosave->pending = false;
	}
	MutexUnlock(&autosave->mutex);
	THREAD_EXIT(0);
}
#endif
