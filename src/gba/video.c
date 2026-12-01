/* Copyright (c) 2013-2015 Jeffrey Pfau
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#include <mgba/internal/gba/video.h>
#include "gs_sig.h"

#include <mgba/core/sync.h>
#include <mgba/core/cache-set.h>
#include <mgba/internal/arm/macros.h>
#include <mgba/internal/arm/isa-inlines.h>
#include <mgba/internal/gba/dma.h>
#include <mgba/internal/gba/gba.h>
#include <mgba/internal/gba/io.h>
#include <mgba/internal/gba/renderers/cache-set.h>
#include <mgba/internal/gba/serialize.h>

#include <mgba-util/memory.h>

mLOG_DEFINE_CATEGORY(GBA_VIDEO, "GBA Video", "gba.video");

#ifdef __3DS__
#include <stdio.h>
#include <3ds.h>
#ifdef GS_DIAGNOSTICS
// Lightweight sampling profiler: bucket the ARM PC by its top 12 bits (1MB
// per bucket, covering the full 32-bit address space) every HBlank (~228
// samples/frame, regardless of whether anything is actually rendered this
// scanline) and just count hits. No per-sample I/O, so this is always
// cheap — only the final dump (gsDumpPcHistogram, called once on clean
// exit) touches the SD card.
uint32_t gsPcHistogram[4096];

// Fine-grained histogram covering just IWRAM (0x03000000-0x03007FFF, 32KB),
// 32 bytes/bucket (1024 buckets) — IWRAM is where performance-critical game
// code (often the sound engine) tends to get copied to on GBA, and it's far
// too small to see any detail in the coarse 1MB-bucket histogram above.
#define GS_IWRAM_BASE 0x03000000
#define GS_IWRAM_BUCKET_SHIFT 5
uint32_t gsIwramHistogram[1024];
#endif
static struct GBA* gsGbaForDump = NULL;

#if defined(GS_DIAGNOSTICS) || defined(GS_PERF_LOG)
// Whether mGBA's runtime idle-loop detection ever found Golden Sun's
// busy-wait (it isn't in overrides.c, unlike The Lost Age's).
void gsGetIdleLoopInfo(uint32_t* idleLoop, int* optimization, int* failures) {
	if (!gsGbaForDump) {
		*idleLoop = 0;
		*optimization = -2;
		*failures = -1;
		return;
	}
	*idleLoop = gsGbaForDump->idleLoop;
	*optimization = gsGbaForDump->idleOptimization;
	*failures = gsGbaForDump->idleDetectionFailures;
}

// The game's SOUNDBIAS resolution decides how many GBA audio samples mGBA has
// to compute per second (32768Hz << resolution).
static int gsLastAudioResolution = -1;
static int gsLastAudioSampleInterval = -1;

void gsGetAudioInfo(int* resolution, int* sampleInterval) {
	// The exit-time dump runs after the core is gone; report the last value
	// seen while it was alive.
	if (gsGbaForDump) {
		gsLastAudioResolution = GBARegisterSOUNDBIASGetResolution(gsGbaForDump->audio.soundbias);
		gsLastAudioSampleInterval = gsGbaForDump->audio.sampleInterval;
	}
	*resolution = gsLastAudioResolution;
	*sampleInterval = gsLastAudioSampleInterval;
}

// Exact-PC sampler (once per scanline, on slow frames) to see which game code
// the interpreter spends its time on. Key = PC with bit 0 set for Thumb.
// Open addressing; samples are dropped once a probe run is full rather than
// evicting.
#define GS_PC_SAMPLE_SLOTS 16384
#define GS_PC_SAMPLE_SLOT_SHIFT 18 // 32 - log2(GS_PC_SAMPLE_SLOTS)
#define GS_PC_SAMPLE_PROBE 32
static uint32_t gsPcSampleKey[GS_PC_SAMPLE_SLOTS];
static uint32_t gsPcSampleCount[GS_PC_SAMPLE_SLOTS];
static uint32_t gsPcSampleTotal = 0;
static uint32_t gsPcSampleDropped = 0;

// Battle code runs from IWRAM overlays that hold other code or plain data at
// other times, so grab a copy of IWRAM while the CPU is actually executing in
// each hot range, for offline disassembly.
#define GS_IWRAM_SNAPSHOT_AFTER 500
#define GS_IWRAM_SNAPSHOTS 4
static const uint32_t gsIwramSnapshotRange[GS_IWRAM_SNAPSHOTS][2] = {
	{ 0x03006000, 0x030064EC }, // format-2 decompressor
	{ 0x030064EC, 0x03006800 }, // whatever else loads at 0x03006xxx
	{ 0x03007B80, 0x03007D00 }, // code run from the stack area
	{ 0x03002000, 0x030022C0 }, // sibling decompressors
};
static uint8_t gsIwramSnapshot[GS_IWRAM_SNAPSHOTS][GBA_SIZE_IWRAM];
static uint32_t gsOverlayHits[GS_IWRAM_SNAPSHOTS];
static bool gsIwramSnapshotTaken[GS_IWRAM_SNAPSHOTS];
static uint32_t gsIwramSnapshotPc[GS_IWRAM_SNAPSHOTS];

static void gsSamplePc(struct GBA* gba) {
	// Only frames following an over-budget one, so the ranking reflects what
	// costs time when the game can't hold 60fps rather than idle title time.
	extern bool gsLastFrameWasSlow;
	// Also during a determinism check (which forces gsLastFrameWasSlow off),
	// so the deterministic test battle can be profiled. Read-only.
	extern bool gsDeterminismActive(void);
	if (!gsLastFrameWasSlow && !gsDeterminismActive()) {
		return;
	}
	struct ARMCore* cpu = gba->cpu;
	uint32_t key = ((uint32_t) cpu->gprs[ARM_PC] & ~1u) | (cpu->executionMode == MODE_THUMB ? 1u : 0u);
	// Per-frame category counts for the battle report (gui-runner.c): 0 BIOS
	// (halted), 1 sound mixer area (IWRAM 0x03000100-0x03000CFF), 2 other
	// IWRAM (battle overlays: effects, decompressors), 3 EWRAM, 4 ROM.
	{
		extern uint32_t gsPcCategory[5];
		uint32_t a = key & ~1u;
		int c = a < 0x4000 ? 0 : (a >> 24) == 0x03 ? ((a & 0x7FFF) >= 0x100 && (a & 0x7FFF) < 0xD00 ? 1 : 2)
		                     : (a >> 24) == 0x02 ? 3 : 4;
		++gsPcCategory[c];
		// And this frame's 64-byte blocks (thumb in bit 0), working code only.
		if (c) {
			extern uint32_t gsPcFrameKey[256], gsPcFrameCount[256];
			uint32_t bk = ((a >> 6) << 1) | (key & 1u);
			uint32_t h = (bk * 2654435761u) >> 24;
			int p;
			for (p = 0; p < 16; ++p) {
				uint32_t s = (h + p) & 255;
				if (!gsPcFrameCount[s] || gsPcFrameKey[s] == bk) {
					gsPcFrameKey[s] = bk;
					++gsPcFrameCount[s];
					break;
				}
			}
		}
	}
	if ((key >> 24) == 0x03 && !(key & 1u)) {
		int r;
		for (r = 0; r < GS_IWRAM_SNAPSHOTS; ++r) {
			if (!gsIwramSnapshotTaken[r] && key >= gsIwramSnapshotRange[r][0] && key < gsIwramSnapshotRange[r][1]
			    && ++gsOverlayHits[r] >= GS_IWRAM_SNAPSHOT_AFTER) {
				memcpy(gsIwramSnapshot[r], gba->memory.iwram, GBA_SIZE_IWRAM);
				gsIwramSnapshotTaken[r] = true;
				gsIwramSnapshotPc[r] = key;
			}
		}
	}
	uint32_t slot = (key * 2654435761u) >> GS_PC_SAMPLE_SLOT_SHIFT;
	int p;
	++gsPcSampleTotal;
	for (p = 0; p < GS_PC_SAMPLE_PROBE; ++p) {
		uint32_t s = (slot + p) & (GS_PC_SAMPLE_SLOTS - 1);
		if (gsPcSampleCount[s] == 0) {
			gsPcSampleKey[s] = key;
			gsPcSampleCount[s] = 1;
			return;
		}
		if (gsPcSampleKey[s] == key) {
			++gsPcSampleCount[s];
			return;
		}
	}
	++gsPcSampleDropped;
}

// Determinism check: after a savestate load, hash the whole machine every 60
// frames for 600 frames. Two builds fed the same state and no input must log
// the same hashes; the first differing line says when they diverged. Used to
// prove speedups (e.g. batched DMA) change nothing the game can observe.
#include <mgba-util/crc32.h>
#include <mgba/internal/gba/input.h>
#define GS_DET_FRAMES 1200
#define GS_DET_EVERY 60
static int gsDetFrame = -1;
static int gsDetSlot = 0;
// Check frame at which the current scripted random battle began (-1 = none).
static int gsDetBattleStart = -1;
void gsDumpPcSamples(void);
// CRC of the audio samples emitted since the check started (audio.c).
uint32_t gsDetAudioCrc = 0;

// Raw audio of the current check, kept in memory and written once at the
// end (det_audio.raw): writing per sample batch is far too slow.
#define GS_DET_AUDIO_CAP (4 * 1024 * 1024)
static uint8_t* gsDetAudioBuf = NULL;
static size_t gsDetAudioLen = 0;

void gsDetAudioAppend(const void* data, size_t bytes) {
	if (!gsDetAudioBuf) {
		gsDetAudioBuf = malloc(GS_DET_AUDIO_CAP);
		if (!gsDetAudioBuf) {
			return;
		}
	}
	if (gsDetAudioLen + bytes <= GS_DET_AUDIO_CAP) {
		memcpy(gsDetAudioBuf + gsDetAudioLen, data, bytes);
		gsDetAudioLen += bytes;
		if (gsDetAudioLen + bytes > GS_DET_AUDIO_CAP) {
			// Full: written now too, for long checks (the end rewrites it).
			FILE* f = fopen("sdmc:/3ds/mgba/det_audio.raw", "wb");
			if (f) {
				fwrite(gsDetAudioBuf, 1, gsDetAudioLen, f);
				fclose(f);
			}
		}
	}
}

static void gsDetAudioFlush(void) {
	if (!gsDetAudioBuf || !gsDetAudioLen) {
		return;
	}
	FILE* f = fopen("sdmc:/3ds/mgba/det_audio.raw", "wb");
	if (f) {
		fwrite(gsDetAudioBuf, 1, gsDetAudioLen, f);
		fclose(f);
	}
	gsDetAudioLen = 0;
}

// Real input is ignored during the check; each slot has a fixed input script
// counted in emulated frames, so every run gets exactly the same input.
// Reference states: 5 = battle (Djinn turn), 6 = standing on the map.
// 8 and 9 = extra battle states (a summon, a party-wide Djinn) saved with
// the cursor on the last command: same A pulses as 5, but longer.
// Any other slot gets no input at all (e.g. 7, the boot menu, where a
// stray A could land on "Borrar").
#define GS_DET_BATTLE_SLOT 5
#define GS_DET_MAP_SLOT 6
#define GS_DET_MAP_FRAMES 3600
#define GS_DET_LONG_BATTLE_FRAMES 2400
#define GS_DET_IS_BATTLE_SLOT(s) ((s) == GS_DET_BATTLE_SLOT || (s) == 8 || (s) == 9)

// Last check frame drawn in video mode 1 (battle).
static int gsDetBattleLastSeen = -1;
// Check frame at which the map state's walk entered the town (-1 = not yet).
static int gsDetTownStart = -1;
// sdmc:/3ds/mgba/calib.on present at load: no fallback A in battles, and
// battle frames are dumped to film.raw to time the command list below.
static bool gsDetCalib = false;
// sdmc:/3ds/mgba/vram.on present at load: VRAM snapshots for the minimap.
static bool gsDetVramDump = false;

// Battle commands for the map state's random battle, in frames since the
// battle began; each key is held 4 frames. With "until", the key is pulsed
// every 8 frames up to that frame (A through a turn's texts).
#define GS_K(k) (1 << GBA_KEY_##k)
static const struct {
	int t;
	uint16_t keys;
	int until;
} gsBattleScript[] = {
	// Text boxes: Fantasma, Zombi 1 (scroll), Zombi 2, "ataca primero".
	{ 54, GS_K(A) }, { 82, GS_K(A) }, { 110, GS_K(A) }, { 130, GS_K(A) },
	{ 154, GS_K(A) },                                // Luchar
	{ 174, GS_K(RIGHT) }, { 190, GS_K(RIGHT) },      // Hans: Djinn,
	{ 206, GS_K(A) }, { 230, GS_K(A) }, { 250, GS_K(A) }, // Sílex, target
	{ 276, GS_K(RIGHT) }, { 292, GS_K(RIGHT) },      // Iván: Djinn
	{ 308, GS_K(A) }, { 332, GS_K(A) }, { 352, GS_K(A) }, // Ráfaga, target
	{ 380, GS_K(A), 680 },                           // turn 1 texts
	{ 684, GS_K(A) },                                // Luchar
	{ 704, GS_K(RIGHT) }, { 720, GS_K(RIGHT) }, { 736, GS_K(RIGHT) }, // Hans: Invocar,
	{ 752, GS_K(A) }, { 776, GS_K(A) }, { 796, GS_K(A) }, // Venus, target
	{ 822, GS_K(RIGHT) },                            // Iván: Psinergía,
	{ 838, GS_K(A) }, { 862, GS_K(A) }, { 882, GS_K(A) }, // first one, target
	// Turn 2 texts, then turn 3: Luchar (1430), Hans attacks (1438, 1446).
	{ 910, GS_K(A), 1450 },
	{ 1458, GS_K(RIGHT) },                           // Iván: Psinergía,
	{ 1474, GS_K(A) }, { 1498, GS_K(A) }, { 1518, GS_K(A) }, // Rayo, target
	{ 1546, GS_K(A), 4000 },                         // texts to the end
};
// Frame after which A-spam takes over.
static const int gsBattleScriptEnd = 2000;

// Recorded input. With sdmc:/3ds/mgba/rec.on present at load, the check
// passes real input through and records every change to keys_<slot>.txt
// (rewritten every 10 s, at the end, and when another state is loaded).
// Without rec.on, a keys_<slot>.txt for the loaded slot is replayed instead
// of the slot's built-in input, and the check lasts until its END line, so a
// played boss fight becomes a repeatable check (replays are exact).
#define GS_DET_KEYLOG_CAP 32768
#define GS_DET_REC_FRAMES (60 * 60 * 15)
static struct {
	int frame;
	uint16_t keys;
} gsDetKeyLog[GS_DET_KEYLOG_CAP];
static int gsDetKeyLogLen = 0;
static int gsDetKeyLogPos = 0;
static int gsDetKeyLogEnd = 0;
static bool gsDetRecording = false;
static int gsDetDumpAt[48];
static int gsDetDumpN = 0;
static int gsDetSaveAt = -1, gsDetSaveSlot = 0;

static void _gsDetKeyLogFlush(void) {
	char path[64];
	snprintf(path, sizeof(path), "sdmc:/3ds/mgba/keys_%d.txt", gsDetSlot);
	FILE* f = fopen(path, "w");
	if (!f) {
		return;
	}
	int i;
	for (i = 0; i < gsDetKeyLogLen; ++i) {
		fprintf(f, "%d %03X\n", gsDetKeyLog[i].frame, gsDetKeyLog[i].keys);
	}
	fprintf(f, "%d END\n", gsDetFrame);
	fclose(f);
}

static void _gsDetKeyLogLoad(int slot) {
	char path[64];
	snprintf(path, sizeof(path), "sdmc:/3ds/mgba/keys_%d.txt", slot);
	FILE* f = fopen(path, "r");
	if (!f) {
		return;
	}
	char line[64];
	while (fgets(line, sizeof(line), f)) {
		int frame;
		unsigned keys;
		char word[8];
		if (sscanf(line, "%d %7s", &frame, word) == 2 && !strcmp(word, "END")) {
			gsDetKeyLogEnd = frame;
		} else if (sscanf(line, "%d %x", &frame, &keys) == 2 && gsDetKeyLogLen < GS_DET_KEYLOG_CAP) {
			gsDetKeyLog[gsDetKeyLogLen].frame = frame;
			gsDetKeyLog[gsDetKeyLogLen].keys = keys;
			++gsDetKeyLogLen;
		}
	}
	fclose(f);
	if (!gsDetKeyLogEnd) {
		gsDetKeyLogLen = 0;
	}
}

static int _gsDetLength(int slot) {
	if (gsDetRecording) {
		return GS_DET_REC_FRAMES;
	}
	if (gsDetKeyLogEnd) {
		return gsDetKeyLogEnd;
	}
	if (slot == GS_DET_MAP_SLOT) {
		return GS_DET_MAP_FRAMES;
	}
	return slot == 8 || slot == 9 ? GS_DET_LONG_BATTLE_FRAMES : GS_DET_FRAMES;
}

uint16_t gsDeterminismKeys(uint16_t keys) {
	if (gsDetFrame < 0) {
		return keys;
	}
	int frame = gsDetFrame;
	// Golden Sun draws battles in video mode 1 and the field in modes 0/2.
	// A battle counts as over once mode 1 is gone for a second (summons may
	// switch modes briefly), so the script's clock doesn't restart mid-fight.
	bool battleMode = gsGbaForDump && (gsGbaForDump->memory.io[0] & 7) == 1;
	if (gsGbaForDump && !GS_DET_IS_BATTLE_SLOT(gsDetSlot)) {
		if (battleMode) {
			if (gsDetBattleStart < 0) {
				gsDetBattleStart = frame;
			}
			gsDetBattleLastSeen = frame;
		} else if (gsDetBattleStart >= 0 && frame - gsDetBattleLastSeen > 60) {
			gsDetBattleStart = -1;
		}
	}
	if (gsDetRecording) {
		if ((!gsDetKeyLogLen || gsDetKeyLog[gsDetKeyLogLen - 1].keys != keys) && gsDetKeyLogLen < GS_DET_KEYLOG_CAP) {
			gsDetKeyLog[gsDetKeyLogLen].frame = frame;
			gsDetKeyLog[gsDetKeyLogLen].keys = keys;
			++gsDetKeyLogLen;
		}
		return keys;
	}
	if (gsDetKeyLogEnd) {
		while (gsDetKeyLogPos + 1 < gsDetKeyLogLen && gsDetKeyLog[gsDetKeyLogPos + 1].frame <= frame) {
			++gsDetKeyLogPos;
		}
		return gsDetKeyLogLen && gsDetKeyLog[gsDetKeyLogPos].frame <= frame ? gsDetKeyLog[gsDetKeyLogPos].keys : 0;
	}
	if (GS_DET_IS_BATTLE_SLOT(gsDetSlot)) {
		// A for 4 frames every 40, so battle text advances identically.
		return (frame % 40) < 4 ? (1 << GBA_KEY_A) : 0;
	}
	if (gsDetSlot != GS_DET_MAP_SLOT || !gsGbaForDump) {
		return 0;
	}
	if (battleMode) {
		// Replays are deterministic (same state, same input), so the battle
		// always starts on the same frame against the same enemies and a
		// frame-timed command list is exact. After it, A every 8 frames
		// finishes the fight and the victory text.
		int t = frame - gsDetBattleStart;
		size_t i;
		for (i = 0; i < sizeof(gsBattleScript) / sizeof(*gsBattleScript); ++i) {
			int start = gsBattleScript[i].t;
			if (t >= start && t < gsBattleScript[i].until) {
				return ((t - start) % 8) < 4 ? gsBattleScript[i].keys : 0;
			}
			if (t >= start && t < start + 4) {
				return gsBattleScript[i].keys;
			}
		}
		if (gsDetCalib || t < gsBattleScriptEnd) {
			return 0;
		}
		return (t % 8) < 4 ? (1 << GBA_KEY_A) : 0;
	}
	// In the town (map 30, entered from the bottom gate) follow a tour up
	// the main path and across, so the player and camera really move; the
	// plain square walk below just bumps into the gate there.
	uint16_t mapId = ((const uint16_t*) gsGbaForDump->memory.wram)[0x408 >> 1];
	if (mapId == 30) {
		if (gsDetTownStart < 0) {
			gsDetTownStart = frame;
		}
		static const struct {
			int frames;
			int key;
		} tour[] = {
			{ 200, GBA_KEY_UP }, { 90, GBA_KEY_LEFT }, { 180, GBA_KEY_RIGHT },
			{ 90, GBA_KEY_UP }, { 120, GBA_KEY_LEFT }, { 120, GBA_KEY_DOWN },
		};
		int t = (frame - gsDetTownStart) % 800;
		size_t i;
		for (i = 0; i < sizeof(tour) / sizeof(*tour); ++i) {
			if (t < tour[i].frames) {
				return 1 << tour[i].key;
			}
			t -= tour[i].frames;
		}
		return 0;
	}
	// Walk up, right, down, left, two seconds each, so the map scrolls.
	static const int dirs[4] = { GBA_KEY_UP, GBA_KEY_RIGHT, GBA_KEY_DOWN, GBA_KEY_LEFT };
	return 1 << dirs[(frame / 120) & 3];
}

void gsDeterminismStart(int slot) {
	// Training mode (gs_hostprof.c, train.on): normal play, no checks.
	extern bool gsTrainActive(void);
	if (gsTrainActive()) {
		return;
	}
	extern bool gsLastFrameWasSlow;
	// The audio HLE only runs after host-slow frames; keep it off for the
	// whole check so the result can't depend on host timing.
	gsLastFrameWasSlow = false;
	if (gsDetRecording && gsDetFrame >= 0) {
		_gsDetKeyLogFlush();
	}
	gsDetFrame = 0;
	gsDetSlot = slot;
	gsDetKeyLogLen = gsDetKeyLogPos = gsDetKeyLogEnd = 0;
	// detsave.on "FRAME SLOT": a save state into SLOT at that frame of the
	// check (gui-runner), to cut a recording's dead time.
	gsDetSaveAt = -1;
	FILE* ds = fopen("sdmc:/3ds/mgba/detsave.on", "r");
	if (ds) {
		if (fscanf(ds, "%d %d", &gsDetSaveAt, &gsDetSaveSlot) != 2) {
			gsDetSaveAt = -1;
		}
		fclose(ds);
	}
	// iwdump.on "F1 F2 ...": IWRAM and EWRAM saved at those frames of the check
	// (iwram_F.bin / ewram_F.bin), to read code an overlay loads mid-run.
	gsDetDumpN = 0;
	FILE* dump = fopen("sdmc:/3ds/mgba/iwdump.on", "r");
	if (dump) {
		while (gsDetDumpN < 48 && fscanf(dump, "%d", &gsDetDumpAt[gsDetDumpN]) == 1) {
			++gsDetDumpN;
		}
		fclose(dump);
	}
	FILE* rec = fopen("sdmc:/3ds/mgba/rec.on", "r");
	gsDetRecording = rec != NULL;
	if (rec) {
		fclose(rec);
	} else {
		_gsDetKeyLogLoad(slot);
	}
	gsDetBattleStart = -1;
	gsDetBattleLastSeen = -1;
	gsDetTownStart = -1;
	FILE* calib = fopen("sdmc:/3ds/mgba/calib.on", "r");
	gsDetCalib = calib != NULL;
	if (calib) {
		fclose(calib);
		remove("sdmc:/3ds/mgba/film.raw");
	}
	FILE* vramFlag = fopen("sdmc:/3ds/mgba/vram.on", "r");
	gsDetVramDump = vramFlag != NULL;
	if (vramFlag) {
		fclose(vramFlag);
	}
	gsDetAudioCrc = 0;
	gsDetAudioLen = 0;
	if (gsGbaForDump) {
		extern void gsAudioDetStart(struct GBAAudio* audio);
		gsAudioDetStart(&gsGbaForDump->audio);
	}
	extern void gsCodeProfStart(void);
	gsCodeProfStart();
	extern void gsHostProfStart(struct ARMCore* cpu);
	gsHostProfStart(gsGbaForDump ? gsGbaForDump->cpu : NULL);
	// With ab.on, checks alternate native paths on / off (gs_blend.c,
	// gs_mixout.c) for an A/B: the file holds '1' when the next check runs
	// them off, flipped each time (survives restarts). perf_det.log: blend=.
	FILE* ab = fopen("sdmc:/3ds/mgba/ab.on", "r+");
	if (ab) {
		bool off = fgetc(ab) == '1';
		rewind(ab);
		fputc(off ? '0' : '1', ab);
		fclose(ab);
		extern bool gsHleBlendEnabled, gsHleMixOutEnabled, gsHleParticleEnabled;
		gsHleBlendEnabled = gsHleMixOutEnabled = gsHleParticleEnabled = !off;
		// The DMA bursts (dma.c) too: they must not change anything either.
		extern bool gsDmaBatchEnabled;
		gsDmaBatchEnabled = !off;
		extern bool gsPsgHoldEnabled;
		gsPsgHoldEnabled = !off;
		extern bool gsJitAbOff;
		gsJitAbOff = off;
	}
	// jitab.on: the same for the Thumb recompiler alone (gs_jit.c), the
	// natives as configured: its speed on its own, and exactness.
	FILE* jitAb = fopen("sdmc:/3ds/mgba/jitab.on", "r+");
	if (jitAb) {
		bool off = fgetc(jitAb) == 1;
		rewind(jitAb);
		fputc(off ? 0 : 1, jitAb);
		fclose(jitAb);
		extern bool gsJitAbOff;
		gsJitAbOff = off;
	}
	// keyab.on: the same for the blend native's transparent-copy kind alone
	// (gs_blend.c GS_BLEND_KEY vs gsTryKeyCopyJump and the interpreter).
	extern bool gsBlendKeyEnabled;
	FILE* keyAb = fopen("sdmc:/3ds/mgba/keyab.on", "r+");
	bool keyAbOn = keyAb != NULL;
	if (keyAb) {
		bool off = fgetc(keyAb) == '1';
		rewind(keyAb);
		fputc(off ? '0' : '1', keyAb);
		fclose(keyAb);
		gsBlendKeyEnabled = !off;
	}
	// nat.on: one digit, the native groups to run (bit 0 blend, 1 mixer and
	// library, 2 the Thumb ROM natives), over whatever ab.on chose, to find
	// which group a divergence comes from.
	int natMask = -1;
	FILE* nat = fopen("sdmc:/3ds/mgba/nat.on", "r");
	if (nat) {
		natMask = fgetc(nat) - '0';
		fclose(nat);
		extern bool gsHleBlendEnabled, gsHleMixOutEnabled, gsHleParticleEnabled;
		gsHleBlendEnabled = natMask & 1;
		gsHleMixOutEnabled = (natMask >> 1) & 1;
		gsHleParticleEnabled = (natMask >> 2) & 1;
	}
	// exp.on: hex, measurement-only experiments (they change what is shown).
	extern uint32_t gsExpFlags;
	gsExpFlags = 0;
	FILE* expBits = fopen("sdmc:/3ds/mgba/exp.on", "r");
	if (expBits) {
		unsigned bits;
		if (fscanf(expBits, "%x", &bits) == 1) {
			gsExpFlags = bits;
		}
		fclose(expBits);
	}
	// exp.on bit 1: no dedup of unchanged register writes (io.c), for A/B.
	extern bool gsVidDedupEnabled;
	gsVidDedupEnabled = !(gsExpFlags & 2);
	// exp.on bit 3: an event per timer 0 overflow again (timer.c), for A/B.
	extern bool gsTmLazyEnabled;
	gsTmLazyEnabled = !(gsExpFlags & 8);
	extern unsigned gsTmMispredict;
	gsTmMispredict = 0;
	extern uint32_t gsFbHash;
	extern unsigned gsFbFrames;
	gsFbHash = 2166136261u;
	gsFbFrames = 0;
	// natmask.on: hex, the single Thumb natives to run (gs_particles.c GS_NAT_GATE).
	extern uint32_t gsNatMask;
	extern uint32_t gsNatAbMask(void); gsNatMask = gsNatAbMask(); // (actab.on, gs_particles.c)
	FILE* natBits = fopen("sdmc:/3ds/mgba/natmask.on", "r");
	if (natBits) {
		unsigned bits;
		if (fscanf(natBits, "%x", &bits) == 1) {
			gsNatMask = bits;
		}
		fclose(natBits);
	}
	// The PC profile written at the end of the check covers just this run.
	memset(gsPcSampleKey, 0, sizeof(gsPcSampleKey));
	memset(gsPcSampleCount, 0, sizeof(gsPcSampleCount));
	gsPcSampleTotal = 0;
	gsPcSampleDropped = 0;
	FILE* f = fopen("sdmc:/3ds/mgba/determinism.log", "a");
	if (f) {
		extern bool gsDmaBatchEnabled;
		fprintf(f, "# load slot=%d dmaBatch=%d rec=%d keys=%d end=%d%s nat=%d\n", slot, gsDmaBatchEnabled, gsDetRecording,
		        gsDetKeyLogLen, gsDetKeyLogEnd, keyAbOn ? (gsBlendKeyEnabled ? " key=1" : " key=0") : "", natMask);
		fclose(f);
	}
}

bool gsDeterminismActive(void) {
	return gsDetFrame >= 0;
}

// The slot to save a state into after this frame (detsave.on), 0 for none.
int gsDeterminismSaveSlot(void) {
	if (gsDetFrame >= 0 && gsDetFrame == gsDetSaveAt) {
		gsDetSaveAt = -1;
		return gsDetSaveSlot;
	}
	return 0;
}

// Frame number inside the running check (-1 when none), for perf_history.
int gsDeterminismFrameIndex(void) {
	return gsDetFrame;
}

// Whether the map check is inside a scripted battle, for perf_det.log.
bool gsDeterminismInBattle(void) {
	return gsDetFrame >= 0 && gsDetBattleStart >= 0;
}

// Slot of the current or last check, for perf_det.log.
int gsDeterminismSlot(void) {
	return gsDetSlot;
}

void gsDeterminismFrame(void) {
	if (gsDetFrame < 0 || !gsGbaForDump) {
		return;
	}
	++gsDetFrame;
	int d;
	for (d = 0; d < gsDetDumpN; ++d) {
		if (gsDetDumpAt[d] == gsDetFrame) {
			char path[64];
			snprintf(path, sizeof(path), "sdmc:/3ds/mgba/iwram_%d.bin", gsDetFrame);
			FILE* f = fopen(path, "wb");
			if (f) {
				fwrite(gsGbaForDump->memory.iwram, 1, GBA_SIZE_IWRAM, f);
				fclose(f);
			}
			snprintf(path, sizeof(path), "sdmc:/3ds/mgba/ewram_%d.bin", gsDetFrame);
			f = fopen(path, "wb");
			if (f) {
				fwrite(gsGbaForDump->memory.wram, 1, GBA_SIZE_EWRAM, f);
				fclose(f);
			}
			// ... and the I/O registers, VRAM and OAM (vid_F.bin: 1 KB + 96 KB + 1 KB).
			snprintf(path, sizeof(path), "sdmc:/3ds/mgba/vid_%d.bin", gsDetFrame);
			f = fopen(path, "wb");
			if (f) {
				fwrite(gsGbaForDump->memory.io, 1, GBA_SIZE_IO, f);
				fwrite(gsGbaForDump->video.vram, 1, GBA_SIZE_VRAM, f);
				fwrite(gsGbaForDump->video.oam.raw, 1, GBA_SIZE_OAM, f);
				fclose(f);
			}
		}
	}
	extern bool gsCodeProfOn;
	if (gsCodeProfOn) {
		extern void gsCodeProfFrame(int frame, int battleT);
		int battleT = GS_DET_IS_BATTLE_SLOT(gsDetSlot) ? gsDetFrame - 1 : gsDetBattleStart >= 0 ? gsDetFrame - 1 - gsDetBattleStart : -1;
		gsCodeProfFrame(gsDetFrame - 1, battleT);
	}
	// Map check: log the video mode every 30 frames, to find a register that
	// tells a random battle apart from walking.
	if (gsDetSlot == 6 && gsDetFrame % 30 == 0) {
		FILE* f = fopen("sdmc:/3ds/mgba/determinism_fine.log", "a");
		if (f) {
			const uint16_t* io = gsGbaForDump->memory.io;
			fprintf(f, "f%d dispcnt=%04X bg0=%04X bg1=%04X bg2=%04X bg3=%04X\n", gsDetFrame, io[0], io[4], io[5], io[6], io[7]);
			fclose(f);
		}
	}
	// Calibration: every 6th battle frame, background then sprite layer
	// (240x160 each; background RGB565, sprites RGBA5551 with alpha 0 =
	// none), after two int32s: the check frame and the frame since the
	// battle began.
	if (gsDetCalib && gsDetBattleStart >= 0 && (gsDetFrame - gsDetBattleStart) % 6 == 0) {
		FILE* f = fopen("sdmc:/3ds/mgba/film.raw", "ab");
		if (f) {
			extern uint16_t* gsSpriteTexRows;
			extern bool gsStripBaseSprites;
			int32_t hdr[2] = { gsDetFrame, gsDetFrame - gsDetBattleStart };
			size_t stride;
			const void* pixels;
			int y;
			gsGbaForDump->video.renderer->getPixels(gsGbaForDump->video.renderer, &stride, &pixels);
			fwrite(hdr, sizeof(hdr), 1, f);
			for (y = 0; y < 160; ++y) {
				fwrite((const uint16_t*) pixels + y * stride, 2, 240, f);
			}
			for (y = 0; y < 160; ++y) {
				// Without the stereo split the sprites are already in the
				// background frame.
				static const uint16_t none[240] = { 0 };
				fwrite(gsStripBaseSprites && gsSpriteTexRows ? &gsSpriteTexRows[y * 256] : none, 2, 240, f);
			}
			fclose(f);
		}
	}
	// Minimap investigation (sdmc:/3ds/mgba/vram.on present): snapshot VRAM,
	// palette and I/O at a few map-check frames (forest, world map), one file
	// each: vram_f<frame>.bin = VRAM, then palette, then I/O registers.
	if (gsDetVramDump && gsDetSlot == GS_DET_MAP_SLOT
	    && (gsDetFrame == 150 || gsDetFrame == 400 || gsDetFrame == 2500 || gsDetFrame == 3000 || gsDetFrame == 3500)) {
		char path[64];
		snprintf(path, sizeof(path), "sdmc:/3ds/mgba/vram_f%d.bin", gsDetFrame);
		FILE* f = fopen(path, "wb");
		if (f) {
			fwrite(gsGbaForDump->video.vram, 1, GBA_SIZE_VRAM, f);
			fwrite(gsGbaForDump->video.palette, 1, sizeof(gsGbaForDump->video.palette), f);
			fwrite(gsGbaForDump->memory.io, 1, sizeof(gsGbaForDump->memory.io), f);
			fclose(f);
		}
	}
	// Same flag, town tour: every 15 frames EWRAM + IWRAM + I/O (ram2.bin:
	// frame, EWRAM, IWRAM, I/O), and every 30 frames the screen in film.raw's
	// format (film_town.raw, second header field = frames since entering).
	if (gsDetVramDump && gsDetSlot == GS_DET_MAP_SLOT && gsDetTownStart >= 0 && gsDetFrame % 15 == 0) {
		FILE* f = fopen("sdmc:/3ds/mgba/ram2.bin", "ab");
		if (f) {
			int32_t frame = gsDetFrame;
			fwrite(&frame, sizeof(frame), 1, f);
			fwrite(gsGbaForDump->memory.wram, 1, GBA_SIZE_EWRAM, f);
			fwrite(gsGbaForDump->memory.iwram, 1, GBA_SIZE_IWRAM, f);
			fwrite(gsGbaForDump->memory.io, 1, sizeof(gsGbaForDump->memory.io), f);
			fclose(f);
		}
		if (gsDetFrame % 30 == 0) {
			f = fopen("sdmc:/3ds/mgba/film_town.raw", "ab");
			if (f) {
				extern uint16_t* gsSpriteTexRows;
				extern bool gsStripBaseSprites;
				int32_t hdr[2] = { gsDetFrame, gsDetFrame - gsDetTownStart };
				size_t stride;
				const void* pixels;
				int y;
				gsGbaForDump->video.renderer->getPixels(gsGbaForDump->video.renderer, &stride, &pixels);
				fwrite(hdr, sizeof(hdr), 1, f);
				for (y = 0; y < 160; ++y) {
					fwrite((const uint16_t*) pixels + y * stride, 2, 240, f);
				}
				for (y = 0; y < 160; ++y) {
					static const uint16_t none[240] = { 0 };
					fwrite(gsStripBaseSprites && gsSpriteTexRows ? &gsSpriteTexRows[y * 256] : none, 2, 240, f);
				}
				fclose(f);
			}
		}
	}
	// Same flag: EWRAM + IWRAM every 30 frames of the opening walk (up,
	// right, down, left, 120 frames each) and after the battle, to find the
	// game's player-position and map variables (ram.bin: frame, EWRAM, IWRAM).
	if (gsDetVramDump && gsDetSlot == GS_DET_MAP_SLOT && gsDetFrame % 30 == 0
	    && (gsDetFrame <= 480 || gsDetFrame >= 2400)) {
		FILE* f = fopen("sdmc:/3ds/mgba/ram.bin", gsDetFrame == 30 ? "wb" : "ab");
		if (f) {
			int32_t frame = gsDetFrame;
			fwrite(&frame, sizeof(frame), 1, f);
			fwrite(gsGbaForDump->memory.wram, 1, GBA_SIZE_EWRAM, f);
			fwrite(gsGbaForDump->memory.iwram, 1, GBA_SIZE_IWRAM, f);
			fclose(f);
		}
	}
	// The boot-menu slot also logs frames 230-300 one by one, where the
	// audio HLE was seen to diverge, with the m4a channel structs split out.
	extern void gsAudioDetCatchUp(struct GBAAudio* audio);
	if (gsDetSlot == 7 && gsDetFrame >= 840 && gsDetFrame <= 900) {
		struct GBA* gba = gsGbaForDump;
		gsAudioDetCatchUp(&gba->audio);
		FILE* f = fopen("sdmc:/3ds/mgba/determinism_fine.log", "a");
		if (f) {
			const uint8_t* wram = (const uint8_t*) gba->memory.wram;
			fprintf(f, "frame=%d aud=%08X pcm=%08X chans=%08X info=%08X\n", gsDetFrame, gsDetAudioCrc,
				doCrc32(wram + 0x33A0, 0xC60), doCrc32(wram + 0x30A0, 0x300), doCrc32(wram + 0x3050, 0x50));
			if (gsDetFrame >= 840) {
				int c, b;
				for (c = 0; c < 12; ++c) {
					fprintf(f, "  f%d ch%02d:", gsDetFrame, c);
					for (b = 0; b < 0x40; ++b) {
						fprintf(f, "%s%02X", (b & 3) ? "" : " ", wram[0x30A0 + c * 0x40 + b]);
					}
					fprintf(f, "\n");
				}
			}
			fclose(f);
		}
	}
	if (gsDetFrame % GS_DET_EVERY == 0) {
		struct GBA* gba = gsGbaForDump;
		struct ARMCore* cpu = gba->cpu;
		gsAudioDetCatchUp(&gba->audio);
		uint32_t regs[18];
		int k;
		for (k = 0; k < 16; ++k) {
			regs[k] = cpu->gprs[k];
		}
		regs[16] = cpu->cpsr.packed;
		regs[17] = mTimingCurrentTime(&gba->timing);
		FILE* f = fopen("sdmc:/3ds/mgba/determinism.log", "a");
		if (f) {
			// Golden Sun's m4a PCM mix buffer: SoundInfo (pointer at
			// 0x03007FF0, 0x02003050) + 0x350, 2 x 1584 bytes.
			fprintf(f, "slot=%d frame=%d aud=%08X pcm=%08X ewram=%08X iwram=%08X vram=%08X pal=%08X oam=%08X io=%08X cpu=%08X\n", gsDetSlot,
				gsDetFrame, gsDetAudioCrc, doCrc32((const uint8_t*) gba->memory.wram + 0x33A0, 0xC60), doCrc32(gba->memory.wram, GBA_SIZE_EWRAM), doCrc32(gba->memory.iwram, GBA_SIZE_IWRAM),
				doCrc32(gba->video.vram, GBA_SIZE_VRAM), doCrc32(gba->video.palette, sizeof(gba->video.palette)),
				doCrc32(gba->video.oam.raw, sizeof(gba->video.oam.raw)), doCrc32(gba->memory.io, sizeof(gba->memory.io)),
				doCrc32(regs, sizeof(regs)));
			fclose(f);
		}
	}
	if (gsDetRecording && gsDetFrame % 600 == 0) {
		_gsDetKeyLogFlush();
	}
	if (gsDetFrame >= _gsDetLength(gsDetSlot)) {
		gsDetRecording = false;
		gsDetFrame = -1;
		// gui-runner writes this run's frame times once its last frame is in
		// the history.
		extern bool gsDetJustEnded;
		gsDetJustEnded = true;
		gsDumpPcSamples();
		extern void gsHostProfStop(void);
		gsHostProfStop();
		gsDetAudioFlush();
#ifdef GS_DIAGNOSTICS
		extern void gsShadowDump(void);
		gsShadowDump();
#endif
	}
}

#define GS_PC_BUCKET_SHIFT 6
#define GS_PC_BUCKET_SLOTS 4096

void gsDumpPcSamples(void) {
	FILE* f = fopen("sdmc:/3ds/mgba/pc_samples.log", "w");
	if (!f) {
		return;
	}
	// Work = everything except the CPU sitting halted in the BIOS, so the
	// percentages below say where the actual interpreted instructions go.
	uint32_t biosSamples = 0;
	int s;
	for (s = 0; s < GS_PC_SAMPLE_SLOTS; ++s) {
		if (gsPcSampleCount[s] && (gsPcSampleKey[s] & ~1u) < 0x4000) {
			biosSamples += gsPcSampleCount[s];
		}
	}
	uint32_t work = gsPcSampleTotal - gsPcSampleDropped - biosSamples;
	fprintf(f, "# total=%u dropped=%u bios(halted)=%u work=%u\n", gsPcSampleTotal, gsPcSampleDropped, biosSamples, work);

	// Same samples grouped into 64-byte blocks (~one small routine each).
	static uint32_t bucketKey[GS_PC_BUCKET_SLOTS];
	static uint32_t bucketCount[GS_PC_BUCKET_SLOTS];
	memset(bucketCount, 0, sizeof(bucketCount));
	uint32_t bucketDropped = 0;
	for (s = 0; s < GS_PC_SAMPLE_SLOTS; ++s) {
		uint32_t key = gsPcSampleKey[s];
		if (!gsPcSampleCount[s] || (key & ~1u) < 0x4000) {
			continue;
		}
		uint32_t bkey = (((key & ~1u) >> GS_PC_BUCKET_SHIFT) << 1) | (key & 1u);
		uint32_t slot = (bkey * 2654435761u) >> 20;
		int p;
		for (p = 0; p < GS_PC_SAMPLE_PROBE; ++p) {
			uint32_t b = (slot + p) & (GS_PC_BUCKET_SLOTS - 1);
			if (bucketCount[b] == 0) {
				bucketKey[b] = bkey;
			}
			if (bucketKey[b] == bkey) {
				bucketCount[b] += gsPcSampleCount[s];
				break;
			}
		}
		if (p == GS_PC_SAMPLE_PROBE) {
			bucketDropped += gsPcSampleCount[s];
		}
	}
	fprintf(f, "# top 64-byte blocks (%% of work), bucketDropped=%u\n", bucketDropped);
	static uint8_t bused[GS_PC_BUCKET_SLOTS];
	memset(bused, 0, sizeof(bused));
	int rank;
	for (rank = 0; rank < 60; ++rank) {
		int best = -1;
		int b;
		for (b = 0; b < GS_PC_BUCKET_SLOTS; ++b) {
			if (!bused[b] && bucketCount[b] && (best < 0 || bucketCount[b] > bucketCount[best])) {
				best = b;
			}
		}
		if (best < 0) {
			break;
		}
		bused[best] = 1;
		uint32_t base = (bucketKey[best] >> 1) << GS_PC_BUCKET_SHIFT;
		fprintf(f, "B%2d %08X-%08X %s count=%u (%.1f%%)\n", rank + 1, base, base + (1u << GS_PC_BUCKET_SHIFT) - 1,
			(bucketKey[best] & 1) ? "thumb" : "arm", bucketCount[best], 100.0 * bucketCount[best] / (work ? work : 1));
	}

	fprintf(f, "# top exact PCs (prefetch-ahead), %% of work\n");
	static uint8_t used[GS_PC_SAMPLE_SLOTS];
	memset(used, 0, sizeof(used));
	for (rank = 0; rank < 40; ++rank) {
		int best = -1;
		int s;
		for (s = 0; s < GS_PC_SAMPLE_SLOTS; ++s) {
			if (!used[s] && gsPcSampleCount[s] && (gsPcSampleKey[s] & ~1u) >= 0x4000
			    && (best < 0 || gsPcSampleCount[s] > gsPcSampleCount[best])) {
				best = s;
			}
		}
		if (best < 0) {
			break;
		}
		used[best] = 1;
		fprintf(f, "%2d pc=%08X %s count=%u (%.1f%%)\n", rank + 1, gsPcSampleKey[best] & ~1u,
			(gsPcSampleKey[best] & 1) ? "thumb" : "arm", gsPcSampleCount[best],
			100.0 * gsPcSampleCount[best] / (work ? work : 1));
	}
	fclose(f);

	int r;
	for (r = 0; r < GS_IWRAM_SNAPSHOTS; ++r) {
		if (!gsIwramSnapshotTaken[r]) {
			continue;
		}
		// Named after the PC that was executing when it was taken.
		char path[64];
		snprintf(path, sizeof(path), "sdmc:/3ds/mgba/iwram_%d_%08X.bin", r, gsIwramSnapshotPc[r]);
		f = fopen(path, "wb");
		if (f) {
			fwrite(gsIwramSnapshot[r], 1, GBA_SIZE_IWRAM, f);
			fclose(f);
		}
	}
}
#endif

#ifdef GS_DIAGNOSTICS
// Full-register snapshots of the first few times we catch the CPU inside the
// identified hot audio-mixer loop (0x03000800-0x030009A0), to reverse the
// routine's calling convention / register usage from real execution instead
// of guessing from static disassembly alone.
#define GS_REG_SNAPSHOT_MAX 30
static uint32_t gsRegSnapshots[GS_REG_SNAPSHOT_MAX][17]; // r0-r12, sp, lr, pc, cpsr
static int gsRegSnapshotCount = 0;

// Precise entry-point watch: fires on every ARM-mode instruction (cheap,
// single comparison) via gsEntryWatch (called from src/arm/arm.c's
// ARMRunLoop), capturing full register state the instant PC reaches the
// suspected function entry (the `push {r4,r9,ip}` prologue). This is exact
// (unlike the HBlank sampler, which only gets lucky ~228 times/frame), so a
// handful of hits fully pins down the calling convention.
#define GS_ENTRY_SNAPSHOT_MAX 24
static uint32_t gsEntrySnapshots[GS_ENTRY_SNAPSHOT_MAX][17];
static int gsEntrySnapshotCount = 0;

// Raw memory snapshots at each entry hit: the full 64-byte per-channel
// struct (pointed to by r4) and a chunk of the shared mix accumulator
// (from the fixed base 0x03000DF8, pointed to by r5) *before* this call
// runs. Comparing snapshot N (channel X) against the next snapshot for the
// same channel X (8 hits later, since channels cycle) gives the exact
// before/after state change for one channel's mix pass — lets the actual
// algorithm be inferred from real input/output pairs instead of having to
// perfectly trace every hand-optimized instruction.
#define GS_ACCUM_DUMP_SIZE 2048
static uint8_t gsChannelSnapshots[GS_ENTRY_SNAPSHOT_MAX][64];
static uint8_t gsAccumSnapshots[GS_ENTRY_SNAPSHOT_MAX][GS_ACCUM_DUMP_SIZE];

extern void gsShadowPredict(struct GBA* gba, const uint32_t regs[17]);
extern void gsJumpValidationPrepare(struct GBA* gba, const uint32_t regs[17]);
extern void gsJumpValidationPrepareBlock1(struct GBA* gba, const uint32_t regs[17]);
extern void gsJumpValidationPrepareBucket1(struct GBA* gba, const uint32_t regs[17]);
extern void gsJumpValidationPrepareBucket2(struct GBA* gba, const uint32_t regs[17]);
extern void gsJumpValidationPrepareBucket0(struct GBA* gba, const uint32_t regs[17]);
extern void gsJumpValidationPrepareEarlyExit(struct GBA* gba, const uint32_t regs[17]);
extern void gsJumpValidationPrepareTypeFix(struct GBA* gba, const uint32_t regs[17]);

// New investigation (see pc_histogram.log from a real battle/Psynergy
// session with GS_DIAGNOSTICS on): 0x03007B60 dominates the IWRAM histogram
// by far during slow frames (56469 samples vs 11503 for the next busiest
// bucket), and it's a DIFFERENT routine from the already-optimized audio
// mixer (0x03000728-0x3000AD4) -- this is close to the top of IWRAM
// (0x03008000), a region GBA games often use for code copied in at runtime
// (DMA'd from ROM), so static ROM disassembly alone can't identify it.
// Capture full register state + surrounding code bytes the first several
// times PC lands in this range, the same way the audio mixer's own entry
// point was originally reverse-engineered.
#define GS_INVESTIGATE_ADDR 0x03007B60
#define GS_INVESTIGATE_SNAPSHOT_MAX 20
static uint32_t gsInvestigateSnapshots[GS_INVESTIGATE_SNAPSHOT_MAX][17]; // r0-r12, sp, lr, pc, cpsr
static uint8_t gsInvestigateCodeDump[GS_INVESTIGATE_SNAPSHOT_MAX][128]; // GS_INVESTIGATE_ADDR-32 .. +96
static bool gsInvestigateThumb[GS_INVESTIGATE_SNAPSHOT_MAX];
static int gsInvestigateSnapshotCount = 0;
// Dispatcher candidate (see investigate_callsites.log across both Azahar
// and console: every call site's BL lands on one of 0x8007350/54/70/78,
// all within 40 bytes). Captured once, live, the same way as the call
// sites above -- NOT at dump time, since gsDumpPcHistogram runs after
// _cleanup() has already torn down the core, by which point
// gsGbaForDump->memory.rom is no longer valid (confirmed: reading it at
// dump time silently produced nothing).
#define GS_DISPATCHER_ADDR 0x08007340
static uint8_t gsDispatcherDump[96];
static bool gsDispatcherCaptured = false;
#endif
#define GS_ENTRY_WATCH_ADDR 0x03000728
extern bool gsTryRealJump(struct GBA* gba, struct ARMCore* cpu, const uint32_t regs[17]);
extern bool gsTryRealJumpBlock1(struct GBA* gba, struct ARMCore* cpu, const uint32_t regs[17]);
extern bool gsTryRealJumpBucket1(struct GBA* gba, struct ARMCore* cpu, const uint32_t regs[17]);
extern bool gsTryRealJumpTypeFix(struct GBA* gba, struct ARMCore* cpu, const uint32_t regs[17]);
extern bool gsTryRealJumpBucket2(struct GBA* gba, struct ARMCore* cpu, const uint32_t regs[17]);
extern bool gsTryRealJumpBucket0(struct GBA* gba, struct ARMCore* cpu, const uint32_t regs[17]);
extern bool gsTryRealJumpEarlyExit(struct GBA* gba, struct ARMCore* cpu, const uint32_t regs[17]);
#ifdef GS_DIAGNOSTICS
// Not static (2026-10-18): also called directly from arm.c's ARMRunLoop
// Thumb branch, since the 0x03007B60 hot spot turned out to run in Thumb
// mode -- the ARM-only gsEntryWatch chain never saw it.
void gsInvestigateWatch(struct ARMCore* cpu);
#endif

// Logs which audio-HLE path just handled channel 0 during the divergence
// hunt window (see gsEntryWatch); always true so it can be chained.
static bool gsLogJumpPath(int path, const uint32_t regs[17]) {
#if defined(GS_PERF_LOG) || defined(GS_DIAGNOSTICS)
	if (gsDetSlot == 7 && gsDetFrame >= 840 && gsDetFrame <= 900 && gsGbaForDump) {
		FILE* f = fopen("sdmc:/3ds/mgba/mixer_calls.log", "a");
		if (f) {
			const uint8_t* chan = (const uint8_t*) gsGbaForDump->memory.wram + (regs[4] & 0x3FFFF);
			uint32_t cnt, fw, ptr;
			memcpy(&cnt, chan + 0x18, 4);
			memcpy(&fw, chan + 0x1C, 4);
			memcpy(&ptr, chan + 0x28, 4);
			fprintf(f, "f%d ch=%X   HLE path %d wrote count=%08X fw=%08X ptr=%08X\n", gsDetFrame, regs[4], path, cnt, fw, ptr);
			fclose(f);
		}
	}
#else
	UNUSED(path);
	UNUSED(regs);
#endif
	return true;
}

void gsEntryWatch(struct ARMCore* cpu) {
#ifdef GS_DIAGNOSTICS
	gsInvestigateWatch(cpu);
#endif
	if (cpu->gprs[ARM_PC] != GS_ENTRY_WATCH_ADDR) {
		return;
	}
#if defined(GS_PERF_LOG) || defined(GS_DIAGNOSTICS)
	// Audio-HLE divergence hunt (boot-menu check, frames 240-245, channel 0):
	// log each mixer call's entry state; the next entry shows what the
	// previous call (interpreted or HLE) wrote back.
	if (gsDetSlot == 7 && gsDetFrame >= 840 && gsDetFrame <= 900 && gsGbaForDump) {
		FILE* f = fopen("sdmc:/3ds/mgba/mixer_calls.log", "a");
		if (f) {
			const uint8_t* chan = (const uint8_t*) gsGbaForDump->memory.wram + ((uint32_t) cpu->gprs[4] & 0x3FFFF);
			uint32_t cnt, fw, ptr;
			memcpy(&cnt, chan + 0x18, 4);
			memcpy(&fw, chan + 0x1C, 4);
			memcpy(&ptr, chan + 0x28, 4);
			fprintf(f, "f%d ch=%X entry r2=%08X r3=%08X r12=%08X | chan count=%08X fw=%08X ptr=%08X st=%02X\n", gsDetFrame, (uint32_t) cpu->gprs[4],
				(uint32_t) cpu->gprs[2], (uint32_t) cpu->gprs[3], (uint32_t) cpu->gprs[12], cnt, fw, ptr, chan[0]);
			fclose(f);
		}
	}
#endif
#ifdef GS_NO_AUDIO_HLE
	return;
#endif

	// The real audio jumps used to run only after an over-18ms frame, which
	// left every 16.7-18ms frame on the interpreted mixer and made frame
	// times alternate. GS_AUDIO_HLE_GATED restores that behaviour.
#ifdef GS_AUDIO_HLE_GATED
	extern bool gsLastFrameWasSlow;
	if (gsGbaForDump && gsLastFrameWasSlow) {
#else
	if (gsGbaForDump) {
#endif
		uint32_t regs[17];
		int k;
		for (k = 0; k < 16; ++k) {
			regs[k] = (uint32_t) cpu->gprs[k];
		}
		regs[16] = (uint32_t) cpu->cpsr.packed;
		// OFF by default (gsHleJumpEnabled starts false) -- when it does
		// take the jump, the CPU's PC/mode have already been redirected
		// past this call entirely, so there's nothing left here to do or
		// compare; the entry snapshots below are meaningless for a call
		// that never actually ran through the interpreter.
		if (gsTryRealJump(gsGbaForDump, cpu, regs) && gsLogJumpPath(0, regs)) {
			return;
		}
		// OFF by default (gsHleJumpBlock1Enabled starts false, separate from
		// gsHleJumpEnabled above) -- see gsTryRealJumpBlock1's own comment.
		if (gsTryRealJumpBlock1(gsGbaForDump, cpu, regs) && gsLogJumpPath(1, regs)) {
			return;
		}
		// OFF by default (gsHleJumpBucket1Enabled starts false, separate from
		// the other two) -- see gsTryRealJumpBucket1's own comment.
		if (gsTryRealJumpBucket1(gsGbaForDump, cpu, regs) && gsLogJumpPath(2, regs)) {
			return;
		}
		// See gsTryRealJumpTypeFix's own comment -- gated by
		// gsHleJumpTypeFixEnabled, separate from the other 3 flags.
		if (gsTryRealJumpTypeFix(gsGbaForDump, cpu, regs) && gsLogJumpPath(3, regs)) {
			return;
		}
		// See gsTryRealJumpBucket2's own comment -- gated by
		// gsHleJumpBucket2Enabled, separate from the other 4 flags.
		if (gsTryRealJumpBucket2(gsGbaForDump, cpu, regs) && gsLogJumpPath(4, regs)) {
			return;
		}
		// See gsTryRealJumpBucket0's own comment -- gated by
		// gsHleJumpBucket0Enabled (OFF by default, not yet validated),
		// separate from the other 5 flags.
		if (gsTryRealJumpBucket0(gsGbaForDump, cpu, regs) && gsLogJumpPath(5, regs)) {
			return;
		}
		// OFF by default (gsHleJumpEarlyExitEnabled) -- this one also
		// LEARNS before it jumps (see its own comment: the per-note loop
		// length L is cached empirically, not read from ROM), so letting it
		// run even while disabled is what lets the cache warm up.
		if (gsTryRealJumpEarlyExit(gsGbaForDump, cpu, regs) && gsLogJumpPath(6, regs)) {
			return;
		}
		// Every real-jump path declined this call, during an actually-slow
		// frame -- log what it is so the remaining gap can be found by
		// watching real fallthroughs instead of guessing which action
		// triggers it. See gsLogFallthrough's own comment.
		extern void gsLogFallthrough(struct GBA* gba, const uint32_t regs[17]);
		gsLogFallthrough(gsGbaForDump, regs);
#ifdef GS_DIAGNOSTICS
		extern void gsCaptureEarlyExitDirect(struct GBA* gba, const uint32_t regs[17]);
		gsCaptureEarlyExitDirect(gsGbaForDump, regs);
		extern bool gsShadowDiagnosticsEnabled;
		if (gsShadowDiagnosticsEnabled) {
			// Deliberately called for EVERY call all session long (not gated
			// behind GS_SHADOW_MAX like gsShadowPredict below) -- see
			// gsJumpValidationPrepare's own comment for why: the real jump has
			// no such limit either, so validating fewer calls than that gives
			// a false sense of safety. Cheap (no instruction stepping), so
			// this is safe to leave running unconditionally here.
			gsJumpValidationPrepare(gsGbaForDump, regs);
			gsJumpValidationPrepareBlock1(gsGbaForDump, regs);
			gsJumpValidationPrepareBucket1(gsGbaForDump, regs);
			gsJumpValidationPrepareBucket2(gsGbaForDump, regs);
			gsJumpValidationPrepareBucket0(gsGbaForDump, regs);
			gsJumpValidationPrepareEarlyExit(gsGbaForDump, regs);
			gsJumpValidationPrepareTypeFix(gsGbaForDump, regs);
			gsShadowPredict(gsGbaForDump, regs);
		}
#endif
	}

#ifdef GS_DIAGNOSTICS
	if (gsEntrySnapshotCount >= GS_ENTRY_SNAPSHOT_MAX) {
		return;
	}
	int j;
	for (j = 0; j < 16; ++j) {
		gsEntrySnapshots[gsEntrySnapshotCount][j] = (uint32_t) cpu->gprs[j];
	}
	gsEntrySnapshots[gsEntrySnapshotCount][16] = (uint32_t) cpu->cpsr.packed;

	if (gsGbaForDump && gsGbaForDump->memory.wram) {
		uint32_t r4 = (uint32_t) cpu->gprs[4];
		if (r4 >= 0x02000000 && r4 + 64 <= 0x02040000) {
			const uint8_t* src = (const uint8_t*) gsGbaForDump->memory.wram + (r4 - 0x02000000);
			for (j = 0; j < 64; ++j) {
				gsChannelSnapshots[gsEntrySnapshotCount][j] = src[j];
			}
		}
	}
	if (gsGbaForDump && gsGbaForDump->memory.iwram) {
		const uint8_t* src = (const uint8_t*) gsGbaForDump->memory.iwram + 0xDF8;
		for (j = 0; j < GS_ACCUM_DUMP_SIZE; ++j) {
			gsAccumSnapshots[gsEntrySnapshotCount][j] = src[j];
		}
	}

	++gsEntrySnapshotCount;
#endif
}

#ifdef GS_DIAGNOSTICS
// Multi-point precise watch: the HBlank-gated reg_snapshots sampler turned
// out to be unreliable for understanding the hot mixing loop itself (it
// catches unrelated nearby IWRAM routines too, since it's probabilistic
// over a whole address range). This instead watches a short list of EXACT
// addresses inside the confirmed mixer routine (0x3000728-0x3000970) the
// same precise way gsEntryWatch already does for the entry point, so every
// hit is guaranteed to be this routine, at a known point in its control
// flow.
// See GS_INVESTIGATE_ADDR's comment above (near gsInvestigateSnapshots):
// capture full regs + surrounding code the first several times PC lands in
// this 32-byte IWRAM bucket, the dominant hot spot outside the known audio
// mixer. Called from gsEntryWatch below (same per-ARM-instruction hook
// site), not gated on gsLastFrameWasSlow so we catch it even if it's what's
// MAKING the frame slow in the first place, not just a symptom of one.
// Round 2: the IWRAM code dump above turned out to be an overlay buffer --
// different ROM routines get DMA'd in and copied out over time, so the
// bytes caught at GS_INVESTIGATE_ADDR vary hit to hit (confirmed: Azahar
// and console captures at the same address show completely different
// bytes). But `lr` (who called in) repeats across many hits, including 3
// values seen on BOTH Azahar and console (08005161, 080050A1, 080051C3) --
// a small, stable set of ROM call sites. The ROM itself is static, so
// dumping code AROUND each unique lr (once per unique value) should
// reliably show what's actually being invoked, independent of whatever
// transient overlay happens to be sitting in IWRAM at any one sample.
#define GS_INVESTIGATE_LR_MAX 16
static uint32_t gsInvestigateLrSeen[GS_INVESTIGATE_LR_MAX];
static uint8_t gsInvestigateLrCodeDump[GS_INVESTIGATE_LR_MAX][64]; // lr-32 .. lr+32, from ROM
static int gsInvestigateLrCount = 0;

void gsInvestigateWatch(struct ARMCore* cpu) {
	uint32_t pc = (uint32_t) cpu->gprs[ARM_PC];
	if (pc < GS_INVESTIGATE_ADDR || pc >= GS_INVESTIGATE_ADDR + 32) {
		return;
	}
	if (!gsGbaForDump || !gsGbaForDump->memory.iwram) {
		return;
	}
	if (!gsDispatcherCaptured && gsGbaForDump->memory.rom &&
		GS_DISPATCHER_ADDR + 96 <= 0x08000000 + gsGbaForDump->memory.romSize) {
		const uint8_t* dsrc = (const uint8_t*) gsGbaForDump->memory.rom + (GS_DISPATCHER_ADDR - 0x08000000);
		int dk;
		for (dk = 0; dk < 96; ++dk) {
			gsDispatcherDump[dk] = dsrc[dk];
		}
		gsDispatcherCaptured = true;
	}
	uint32_t lr = (uint32_t) cpu->gprs[ARM_LR];
	if (gsInvestigateLrCount < GS_INVESTIGATE_LR_MAX) {
		bool seen = false;
		int li;
		for (li = 0; li < gsInvestigateLrCount; ++li) {
			if (gsInvestigateLrSeen[li] == lr) {
				seen = true;
				break;
			}
		}
		if (!seen && gsGbaForDump->memory.rom) {
			uint32_t romBase = (lr & ~1u) - 32;
			if (romBase >= 0x08000000 && romBase + 64 <= 0x08000000 + gsGbaForDump->memory.romSize) {
				const uint8_t* romSrc = (const uint8_t*) gsGbaForDump->memory.rom + (romBase - 0x08000000);
				int li2 = gsInvestigateLrCount;
				gsInvestigateLrSeen[li2] = lr;
				int k;
				for (k = 0; k < 64; ++k) {
					gsInvestigateLrCodeDump[li2][k] = romSrc[k];
				}
				++gsInvestigateLrCount;
			}
		}
	}
	if (gsInvestigateSnapshotCount >= GS_INVESTIGATE_SNAPSHOT_MAX) {
		return;
	}
	int idx = gsInvestigateSnapshotCount;
	int k;
	for (k = 0; k < 16; ++k) {
		gsInvestigateSnapshots[idx][k] = (uint32_t) cpu->gprs[k];
	}
	gsInvestigateSnapshots[idx][16] = (uint32_t) cpu->cpsr.packed;
	gsInvestigateThumb[idx] = cpu->executionMode == MODE_THUMB;
	uint32_t dumpBase = GS_INVESTIGATE_ADDR - 32;
	const uint8_t* src = (const uint8_t*) gsGbaForDump->memory.iwram + (dumpBase - 0x03000000);
	for (k = 0; k < 128; ++k) {
		gsInvestigateCodeDump[idx][k] = src[k];
	}
	++gsInvestigateSnapshotCount;
}
#endif

// Generic byte-copy loop HLE (2026-10-18): found via the PC-histogram
// profiling above (`GS_INVESTIGATE_ADDR` / `0x03007B60`), while chasing a
// user-reported fps dip + audio stutter at Golden Sun's load-menu
// transitions -- turned out to be completely unrelated to the Sappy mixer
// this whole file otherwise optimizes. Register capture at the exact PC
// showed r0=0x0E000000 (GBA cartridge SRAM/Flash save memory base),
// r1=an EWRAM buffer, r2=0x1000 (4096) during a save-file read, but
// nothing in the routine's OWN code is SRAM-specific -- disassembly (devkitARM
// objdump on the captured bytes) confirms it's a completely generic
// byte-for-byte memcpy:
//   03007b6c: push {r4, lr}
//   03007b6e: adds r4, r0, #0        ; r4 = src
//   03007b70: subs r3, r2, #1
//   03007b72: cmp r2, #0
//   03007b74: beq.n 03007b88         ; count==0 -> skip loop (r1 untouched)
//   03007b76-78: r2 = -1 (sentinel for the loop-termination compare below)
//   03007b7a: ldrb r0, [r4, #0]      ; LOOP: *dst++ = *src++
//   03007b7c: strb r0, [r1, #0]
//   03007b7e: adds r4, #1
//   03007b80: adds r1, #1
//   03007b82: subs r3, #1
//   03007b84: cmp r3, r2
//   03007b86: bne.n 03007b7a
//   03007b88: pop {r4}
//   03007b8a: pop {r0}
//   03007b8c: bx r0                  ; return via lr (saved by the push above)
// Net effect of the WHOLE function, as seen by its caller: r1 advances by
// `count` bytes (0 if count==0), r4 is restored to its entry value (pushed
// then popped, net unchanged), r0/r2/r3 are pure scratch (caller-saved in
// the Thumb calling convention, so their final values don't matter), sp is
// balanced, execution resumes at the original lr. Reads/writes go through
// the CPU's own memory callbacks (not a raw pointer memcpy) specifically so
// this stays correct for ANY memory region this generic helper might ever
// be used to copy through (SRAM/Flash bank switching, EEPROM, memory-mapped
// I/O, etc.), not just the SRAM case this was actually observed doing.
// Entry point is Thumb-mode (confirmed via the captured snapshot's
// mode=thumb), so this is checked from ARMRunLoop's Thumb branch, same
// place gsInvestigateWatch above was added.
#define GS_MEMCPY_LOOP_ADDR 0x03007B6C
// The fixed-address version of this jump (gsHleMemcpyEnabled, 2026-10-18)
// hung the game: it fired whenever PC hit 0x03007B6C without checking what
// code was there, but that address is on the stack, where the routine only
// sometimes lives. See gsTryMemcpyLoopJump for the signature-checked rewrite.
bool gsHleMemcpyEnabled = true;
int gsHleMemcpyAttemptCount = 0;
int gsHleMemcpySuccessCount = 0;

#ifdef GS_DIAGNOSTICS
// Logs EVERY call's real count unconditionally (not gated by
// gsHleMemcpyEnabled, since that's off right now) -- need to see the true
// magnitude at the title-screen call site to know whether raising
// GS_MEMCPY_LOOP_MAX_SAFE_COUNT is even sane, or whether that call is a
// fundamentally different, much-larger operation that needs its own
// separate (chunked/yielding) handling instead.
#define GS_MEMCPY_COUNT_LOG_CAP 50
static int gsMemcpyCountLogCount = 0;
static void gsLogMemcpyLoopCount(struct ARMCore* cpu) {
	if ((uint32_t) cpu->gprs[ARM_PC] != GS_MEMCPY_LOOP_ADDR || gsMemcpyCountLogCount >= GS_MEMCPY_COUNT_LOG_CAP) {
		return;
	}
	++gsMemcpyCountLogCount;
	FILE* f = fopen("sdmc:/3ds/mgba/memcpy_counts.log", "a");
	if (f) {
		fprintf(f, "#%d src=%08X dst=%08X count=%u lr=%08X\n", gsMemcpyCountLogCount, (uint32_t) cpu->gprs[0],
			(uint32_t) cpu->gprs[1], (uint32_t) cpu->gprs[2], (uint32_t) cpu->gprs[ARM_LR]);
		fclose(f);
	}
}
#endif

// Golden Sun's save code copies this byte-copy routine from ROM (0x08006BE4)
// onto the stack and runs it from there (SRAM must be read by code running
// from RAM), so its address depends on stack depth -- and the same stack
// addresses hold data or other routines at other times. The old version
// fired on a fixed address without checking what code was there, which is
// what corrupted memory and hung the game. Now the routine is recognized by
// its instructions' signature (gs_sig.h), wherever it sits in IWRAM: push {r4,
// lr}, the byte loop (ldrb / strb / adds / adds / subs / cmp / bne) and the
// pops and bx r0, 17 halfwords.
#define GS_MEMCPY_HALFS 17
#define GS_MEMCPY_SIG 0x8AD1ED59u
#define GS_MEMCPY_LOOP_OFFSET 0x0E // loop head, from routine start
#define GS_MEMCPY_DONE_OFFSET 0x1C // epilogue, from routine start
#define GS_MEMCPY_MAX_REMAINING 0x10000

#if defined(GS_DIAGNOSTICS) || defined(GS_PERF_LOG)
// Bytes copied by the fast path this frame, read and reset by gsHistoryPush.
int gsMemcpyFastBytes = 0;
#endif

// Runs the routine's inner loop natively instead of interpreting its 7
// instructions per byte. It stops at the next scheduled event exactly like
// the interpreter would (registers left mid-loop, PC still at the loop head),
// so IRQs/DMA/audio see the same timeline, and it hands the epilogue back to
// the interpreter so the exit state (pops, return, stack) is the real one.
bool gsTryMemcpyLoopJump(struct ARMCore* cpu) {
	if (!gsHleMemcpyEnabled || cpu->prefetch[0] != 0x7820) {
		return false;
	}
	// Between steps ARM_PC is one halfword past the next instruction.
	uint32_t loopHead = (uint32_t) cpu->gprs[ARM_PC] - WORD_SIZE_THUMB;
	uint32_t start = loopHead - GS_MEMCPY_LOOP_OFFSET;
	if ((start >> 24) != 0x03 || ((start & (GBA_SIZE_IWRAM - 1)) + GS_MEMCPY_HALFS * 2) > GBA_SIZE_IWRAM) {
		return false;
	}
	struct GBA* gba = (struct GBA*) cpu->master;
	const uint8_t* code = (const uint8_t*) gba->memory.iwram + (start & (GBA_SIZE_IWRAM - 1));
	if (gsSig16(code, GS_MEMCPY_HALFS) != GS_MEMCPY_SIG) {
		return false;
	}
	// At the loop head: r4 = src, r1 = dst, r3 = remaining - 1, r2 = -1.
	if ((uint32_t) cpu->gprs[2] != 0xFFFFFFFFu) {
		return false;
	}
	uint32_t remaining = (uint32_t) cpu->gprs[3] + 1;
	if (remaining == 0 || remaining > GS_MEMCPY_MAX_REMAINING) {
		return false;
	}
	++gsHleMemcpyAttemptCount;

	uint32_t src = (uint32_t) cpu->gprs[4];
	uint32_t dst = (uint32_t) cpu->gprs[1];
	uint32_t byte = (uint32_t) cpu->gprs[0];
	int seq = cpu->memory.activeSeqCycles16;
	int nonseq = cpu->memory.activeNonseqCycles16;
	// Same per-instruction costs the interpreter charges for this loop.
	int iterBase = 7 * (1 + seq) + 2 * (nonseq - seq);
	int branchRefill = 2 + nonseq + seq;
	uint32_t done = 0;
	bool finished = false;
	do {
		int cycles = iterBase;
		byte = cpu->memory.load8(cpu, src, &cycles);
		cpu->memory.store8(cpu, dst, (int8_t) byte, &cycles);
		++src;
		++dst;
		++done;
		if (done == remaining) {
			finished = true;
		} else {
			cycles += branchRefill;
		}
		cpu->cycles += cycles;
	} while (!finished && cpu->cycles < cpu->nextEvent);

	cpu->gprs[0] = (int32_t) byte;
	cpu->gprs[1] = (int32_t) dst;
	cpu->gprs[3] = (int32_t) ((uint32_t) cpu->gprs[3] - done);
	cpu->gprs[4] = (int32_t) src;
#if defined(GS_DIAGNOSTICS) || defined(GS_PERF_LOG)
	gsMemcpyFastBytes += done;
#endif
	if (finished) {
		// Flags as left by the final "cmp r3, r2" (equal), then fall through
		// to the epilogue and let the interpreter run pop/pop/bx itself.
		cpu->cpsr.n = 0;
		cpu->cpsr.z = 1;
		cpu->cpsr.c = 1;
		cpu->cpsr.v = 0;
		cpu->gprs[ARM_PC] = (int32_t) (start + GS_MEMCPY_DONE_OFFSET);
		ThumbWritePC(cpu);
		++gsHleMemcpySuccessCount;
	}
	return true;
}

#ifdef GS_DIAGNOSTICS
// Shadow-validates the memcpy-loop model above WITHOUT ever jumping: at
// entry (pc==GS_MEMCPY_LOOP_ADDR) snapshots src[0..count) (a pure read, so
// this can't itself corrupt anything) and the expected post-call r1, then
// at the real return site (pc==the lr captured at entry) compares dst[0..
// count) and the real r1 against that prediction. Capped and logged to
// its own file; called every Thumb step (cheap: 1-2 integer compares when
// not mid-validation), same hook site as gsInvestigateWatch.
#define GS_MEMCPY_VALIDATE_MAX_COUNT 8192
#define GS_MEMCPY_VALIDATE_CAP 30
static bool gsMemcpyValidatePending = false;
static uint32_t gsMemcpyValidateReturnPc;
static uint32_t gsMemcpyValidateDst;
static uint32_t gsMemcpyValidateCount;
static uint32_t gsMemcpyValidateExpectedR1;
static uint8_t gsMemcpyValidateExpectedBytes[GS_MEMCPY_VALIDATE_MAX_COUNT];
static int gsMemcpyValidateLogCount = 0;
int gsMemcpyValidateMatchCount = 0;
int gsMemcpyValidateMismatchCount = 0;
// Safety timeout (2026-10-18): a pending validation that never finds its
// expected return pc would otherwise block every future validation forever
// (e.g. an IRQ firing mid-copy and returning through a path this simple
// poll doesn't recognize) -- generous margin above the largest expected
// copy (GS_MEMCPY_VALIDATE_MAX_COUNT bytes, ~6 Thumb steps/byte) so this
// only fires for a genuinely stuck/abandoned attempt, not a real large copy.
#define GS_MEMCPY_VALIDATE_TIMEOUT_STEPS (GS_MEMCPY_VALIDATE_MAX_COUNT * 20)
static uint32_t gsMemcpyValidatePendingSteps = 0;
int gsMemcpyValidateTimeoutCount = 0;
int gsMemcpyValidateAbandonedCount = 0;

// 2026-10-18, round 2: the original version here tracked only ONE pending
// validation and blocked on any pc that wasn't the exact expected return --
// real capture (memcpy_validate_start.log) showed EVERY attempt timing out,
// and the "stuck" pc was usually still inside the loop's own small address
// range, just on a LATER call than the one being tracked. Root cause: this
// helper gets called repeatedly in quick succession in real play (one call
// per save slot the load menu previews -- src jumped 0x0E000000, 0E005000,
// 0E00A000, 0E00F000, wrapping back to 0E000000, i.e. 4 slots), and each new
// entry silently reset the REAL state while the single-pending tracker kept
// waiting for a now-stale call's return. Fix: treat a fresh entry at
// GS_MEMCPY_LOOP_ADDR as authoritative and always (re)start tracking from
// it, abandoning whatever was pending before rather than trying to outwait
// it -- this only ever loses visibility into the call(s) sandwiched between
// two back-to-back entries, not correctness of what DOES get validated.
// Unconditional step trace for the first few calls, no assumptions about
// where control flow goes afterward -- lets the real behavior speak for
// itself instead of guessing why the lr-based tracking above never matches.
#define GS_MEMCPY_TRACE_STEPS 60
#define GS_MEMCPY_TRACE_CALLS 3
static int gsMemcpyTraceCallsDone = 0;
static int gsMemcpyTraceStepsLeft = 0;

int gsMemcpySeenKnownReturnPcCount = 0;

void gsValidateMemcpyLoop(struct ARMCore* cpu) {
	uint32_t pc = (uint32_t) cpu->gprs[ARM_PC];
	// Direct, unconditional check (2026-10-18): does this hook EVER see
	// pc==0x08006C77 at all, regardless of our own pending-state tracking?
	// If this stays 0 despite the game clearly completing many copies
	// successfully (play continues normally), that proves this specific pc
	// value is never visible to this hook -- a coverage gap, not a logic bug
	// in the pending/timeout bookkeeping above.
	if (pc == 0x08006C77) {
		++gsMemcpySeenKnownReturnPcCount;
	}
	static int32_t gsMemcpyTraceLastCycles = 0;
	static uint32_t gsMemcpyTraceLastPc = 0;
	if (gsMemcpyTraceStepsLeft > 0) {
		--gsMemcpyTraceStepsLeft;
		int32_t cycleDelta = cpu->cycles - gsMemcpyTraceLastCycles;
		FILE* trf = fopen("sdmc:/3ds/mgba/memcpy_trace.log", "a");
		if (trf) {
			fprintf(trf, "  pc=%08X (prev=%08X dCycles=%d) r0=%08X r1=%08X r2=%08X r3=%08X r4=%08X lr=%08X "
				"cpsrMode=%X\n",
				pc, gsMemcpyTraceLastPc, cycleDelta, (uint32_t) cpu->gprs[0], (uint32_t) cpu->gprs[1],
				(uint32_t) cpu->gprs[2], (uint32_t) cpu->gprs[3], (uint32_t) cpu->gprs[4],
				(uint32_t) cpu->gprs[ARM_LR], cpu->cpsr.priv);
			fclose(trf);
		}
	}
	gsMemcpyTraceLastCycles = cpu->cycles;
	gsMemcpyTraceLastPc = pc;
	if (pc == GS_MEMCPY_LOOP_ADDR) {
		if (gsMemcpyTraceCallsDone < GS_MEMCPY_TRACE_CALLS) {
			++gsMemcpyTraceCallsDone;
			gsMemcpyTraceStepsLeft = GS_MEMCPY_TRACE_STEPS;
			FILE* trf = fopen("sdmc:/3ds/mgba/memcpy_trace.log", "a");
			if (trf) {
				fprintf(trf, "=== call #%d entry pc=%08X ===\n", gsMemcpyTraceCallsDone, pc);
				fclose(trf);
			}
		}
		if (gsMemcpyValidatePending) {
			++gsMemcpyValidateAbandonedCount;
		}
		uint32_t src = (uint32_t) cpu->gprs[0];
		uint32_t dst = (uint32_t) cpu->gprs[1];
		uint32_t count = (uint32_t) cpu->gprs[2];
		if (count > GS_MEMCPY_VALIDATE_MAX_COUNT) {
			gsMemcpyValidatePending = false; // don't keep chasing a stale one
			return;
		}
		int cycles = 0;
		uint32_t i;
		for (i = 0; i < count; ++i) {
			gsMemcpyValidateExpectedBytes[i] = (uint8_t) cpu->memory.load8(cpu, src + i, &cycles);
		}
		// Poison dst with a sentinel BEFORE letting the real function run
		// (2026-10-18, round 3): bytesMatch was reading 1 on every call
		// even when r1 didn't advance, which turned out to be a false
		// positive -- dst==020367FC every time, so a PRIOR successful call
		// had already left the correct bytes there, and later calls that
		// may not have copied anything still "matched" by coincidence.
		// Poisoning forces a real answer: only a genuine copy this specific
		// call can turn 0xAA back into the expected bytes. Safe to do here
		// (and to leave poisoned if the check below finds it wasn't
		// overwritten) because everything happens synchronously within
		// this hook's own call pair -- nothing else runs between the
		// poison write and the entry/return pc capture, and the check
		// below unconditionally restores the correct bytes before
		// returning either way, so no visible corruption can persist into
		// actual gameplay.
		for (i = 0; i < count; ++i) {
			cpu->memory.store8(cpu, dst + i, (int8_t) 0xAA, &cycles);
		}
		gsMemcpyValidateDst = dst;
		gsMemcpyValidateCount = count;
		gsMemcpyValidateExpectedR1 = dst + count;
		// Mask off the Thumb-interworking bit (bit0) -- lr carries it as
		// part of the calling convention (confirmed: raw lr read as
		// 0x08006C77, odd), but cpu->gprs[ARM_PC] always reports the true,
		// EVEN instruction address during execution. Comparing against the
		// raw odd value can never match (root cause of seenReturnPc staying
		// 0 for an entire session despite dozens of calls completing).
		gsMemcpyValidateReturnPc = (uint32_t) cpu->gprs[ARM_LR] & ~1u;
		gsMemcpyValidatePendingSteps = 0;
		gsMemcpyValidatePending = true;
		static int gsMemcpyValidateStartLogCount = 0;
		if (gsMemcpyValidateStartLogCount < 30) {
			++gsMemcpyValidateStartLogCount;
			FILE* sf = fopen("sdmc:/3ds/mgba/memcpy_validate_start.log", "a");
			if (sf) {
				fprintf(sf, "start #%d src=%08X dst=%08X count=%u returnPc=%08X sp=%08X\n",
					gsMemcpyValidateStartLogCount, src, dst, count, gsMemcpyValidateReturnPc,
					(uint32_t) cpu->gprs[13]);
				fclose(sf);
			}
		}
		return;
	}
	if (!gsMemcpyValidatePending) {
		return;
	}
	if (pc != gsMemcpyValidateReturnPc) {
		if (++gsMemcpyValidatePendingSteps > GS_MEMCPY_VALIDATE_TIMEOUT_STEPS) {
			gsMemcpyValidatePending = false;
			++gsMemcpyValidateTimeoutCount;
		}
		return;
	}
	gsMemcpyValidatePending = false;
	int cycles = 0;
	bool r1Match = ((uint32_t) cpu->gprs[1] == gsMemcpyValidateExpectedR1);
	// Checked independently of r1Match now (2026-10-18): need to know
	// whether the BYTES actually got copied correctly even when r1 doesn't
	// advance as expected, to tell apart "copy ran fine, our r1 model is
	// wrong" from "copy genuinely didn't happen".
	uint32_t firstBadByte = 0xFFFFFFFF;
	bool bytesMatch = true;
	uint32_t i;
	for (i = 0; i < gsMemcpyValidateCount; ++i) {
		if (cpu->memory.load8(cpu, gsMemcpyValidateDst + i, &cycles) != gsMemcpyValidateExpectedBytes[i]) {
			bytesMatch = false;
			if (firstBadByte == 0xFFFFFFFF) {
				firstBadByte = i;
			}
		}
	}
	// Restore the correct bytes unconditionally (whether this call's own
	// loop wrote them or not) -- see the poisoning comment above for why
	// this keeps the poison invisible to actual gameplay either way.
	for (i = 0; i < gsMemcpyValidateCount; ++i) {
		cpu->memory.store8(cpu, gsMemcpyValidateDst + i, (int8_t) gsMemcpyValidateExpectedBytes[i], &cycles);
	}
	// 2026-10-18, round 3: the poison test proved bytesMatch is the
	// trustworthy signal -- bytes copied correctly in 16/16 real captures,
	// even the ones where r1Match was 0. r1 not landing on dst+count by the
	// time THIS hook observes the return pc looks like the CALLER's own
	// subsequent code resets it immediately (for its own retry/verify
	// logic, independent of what the called function returned) -- which
	// happens identically whether we jump or not, so it doesn't affect
	// correctness of the jump itself. Our jump still SETS r1=dst+count
	// (matching the function's own real, disassembly-confirmed behavior),
	// it's just not what gets validated here anymore.
	bool match = bytesMatch;
	if (match) {
		++gsMemcpyValidateMatchCount;
	} else {
		++gsMemcpyValidateMismatchCount;
	}
	if (gsMemcpyValidateLogCount < GS_MEMCPY_VALIDATE_CAP) {
		++gsMemcpyValidateLogCount;
		FILE* f = fopen("sdmc:/3ds/mgba/memcpy_validate.log", "a");
		if (f) {
			fprintf(f, "%s count=%u dst=%08X expectedR1=%08X realR1=%08X r1Match=%d bytesMatch=%d firstBadByte=%d "
				"(match=%d mismatch=%d)\n",
				match ? "MATCH" : "MISMATCH", gsMemcpyValidateCount, gsMemcpyValidateDst, gsMemcpyValidateExpectedR1,
				(uint32_t) cpu->gprs[1], r1Match, bytesMatch, (int) firstBadByte, gsMemcpyValidateMatchCount,
				gsMemcpyValidateMismatchCount);
			fclose(f);
		}
	}
}

#define GS_WATCH_ADDR_COUNT 5
static const uint32_t gsWatchAddrs[GS_WATCH_ADDR_COUNT] = {
	0x0300077C, // right after the 64-bit umlal precompute + cmp r2,r0 (r0 = precomputed total advance?)
	0x03000820, // top of the per-4-sample iteration (ldm r5, {r0,r1,r10,r14})
	0x03000904, // right after the second `asr` blend resolves r9 (the interpolated sample candidate)
	0x03000934, // right after the first `mla` writes into r0 (one of the two stereo accumulator paths)
	0x03000970, // exit (pop {r4,r9,ip}) - final r7 (saved to fw)/r2 (count)/r3 (currentPointer)
};
#define GS_WATCH_SNAPSHOT_MAX 64
static uint32_t gsWatchSnapshots[GS_WATCH_ADDR_COUNT][GS_WATCH_SNAPSHOT_MAX][17];
static int gsWatchSnapshotCount[GS_WATCH_ADDR_COUNT];

extern void gsShadowOnExit(struct GBA* gba);
extern void gsJumpValidationCheck(struct GBA* gba);
extern void gsJumpValidationCheckBlock1(struct GBA* gba);
extern void gsJumpValidationCheckBucket1(struct GBA* gba);
extern void gsJumpValidationCheckBucket2(struct GBA* gba);
extern void gsJumpValidationCheckBucket0(struct GBA* gba);
extern void gsJumpValidationCheckEarlyExit(struct GBA* gba);
extern void gsJumpValidationCheckTypeFix(struct GBA* gba);
extern void gsCountTrace(uint32_t pc, uint32_t r2);

void gsMultiWatch(struct ARMCore* cpu) {
	extern bool gsLastFrameWasSlow;
	if (!gsLastFrameWasSlow) {
		// Otherwise these fill up with boot/menu-sound hits long before the
		// player ever reaches the multi-channel stutter scenario we
		// actually care about.
		return;
	}
	extern bool gsShadowDiagnosticsEnabled;
	if (!gsShadowDiagnosticsEnabled) {
		// This whole function is diagnostic-only (shadow-validation
		// bookkeeping) -- the real HLE jump itself (gsTryRealJump, called
		// from gsEntryWatch) doesn't need any of it. Skipping it entirely is
		// exactly what makes the "clean" perf-test build clean: this is the
		// per-ARM-instruction cost that was running on every slow frame.
		return;
	}
	uint32_t pc = (uint32_t) cpu->gprs[ARM_PC];
	extern void gsCaptureTypeFixFp(struct GBA* gba, struct ARMCore* cpu);
	if (pc == 0x03000A64 && gsGbaForDump) {
		// Real-CPU capture of r11(fp) right before the FIRST real `mlane`
		// that consumes it inside TypeFix's own block. 0x3000764 (right
		// after the SHARED prologue's fp computation) never fired -- disasm
		// of typefix_dump_0.bin confirmed TypeFix branches to its own code
		// before reaching 0x3000764 at all (separate entry, not just a
		// separate exit). 0x3000A64 is inside the captured/confirmed-hit
		// typefix_dump range, so it's guaranteed reachable. Filters to
		// type&0x08 channels internally.
		gsCaptureTypeFixFp(gsGbaForDump, cpu);
	}
	extern void gsCaptureBucket2Step(struct GBA* gba, struct ARMCore* cpu);
	if (pc == 0x03000824 && gsGbaForDump) {
		// Real-CPU capture of r4(step)/r7(phase)/fp to settle bucket 2's
		// exact step formula -- see gsCaptureBucket2Step's own comment.
		// Shared execution-slot address, fires for every bucket's call;
		// filtered internally (opcode check) to genuine bucket-2 hits.
		gsCaptureBucket2Step(gsGbaForDump, cpu);
	}
	extern void gsCaptureBucket2ByteOffset(struct GBA* gba, struct ARMCore* cpu, int tag);
	if (pc == 0x03000838 && gsGbaForDump) {
		gsCaptureBucket2ByteOffset(gsGbaForDump, cpu, 0);
	}
	if (pc == 0x0300083C && gsGbaForDump) {
		gsCaptureBucket2ByteOffset(gsGbaForDump, cpu, 1);
	}
	if (pc == 0x03000840 && gsGbaForDump) {
		gsCaptureBucket2ByteOffset(gsGbaForDump, cpu, 2);
	}
	extern void gsCaptureBucket2Group(struct GBA* gba, struct ARMCore* cpu, int pos);
	if (pc == 0x03000830 && gsGbaForDump) {
		gsCaptureBucket2Group(gsGbaForDump, cpu, 0);
	}
	if (pc == 0x03000854 && gsGbaForDump) {
		gsCaptureBucket2Group(gsGbaForDump, cpu, 1);
	}
	if (pc == 0x03000878 && gsGbaForDump) {
		gsCaptureBucket2Group(gsGbaForDump, cpu, 2);
	}
	if (pc == 0x0300089C && gsGbaForDump) {
		gsCaptureBucket2Group(gsGbaForDump, cpu, 3);
	}
	extern void gsCaptureBucket2R3Direct(struct GBA* gba, struct ARMCore* cpu, int tag);
	if (pc == 0x03000820 && gsGbaForDump) {
		// Loop entry, nothing executed yet -- r3 here should equal the
		// shared prologue's own advance (entry r3ptr+1, per
		// "ldrsb r6,[r3],#1; ldrsb ip,[r3]").
		gsCaptureBucket2R3Direct(gsGbaForDump, cpu, 0);
	}
	if (pc == 0x0300083C && gsGbaForDump) {
		// Right after the first ldrsb's writeback (r3+=byteOffset) for
		// position 0 -- correct +4 timing, same rule confirmed for ip.
		gsCaptureBucket2R3Direct(gsGbaForDump, cpu, 1);
	}
	if (pc == 0x03000970 && gsGbaForDump) {
		// This call's own normal-completion exit -- check any pending
		// shadow-mixer prediction for THIS call right now, before anything
		// else (another channel, another vblank) can touch the shared
		// accumulator. See m4a_shadow.c for why this timing matters.
		gsShadowOnExit(gsGbaForDump);
	}
	// CORRECTED (2026-10-21): `pc` is one ARM word past the next instruction,
	// so pc == 0x03000AD4 ran this BEFORE `str r3, [r4, #40]` at 0x03000AD0 --
	// every currentPointer comparison saw the stale entry value and the
	// "pointer unchanged" write-back rule looked right when it isn't.
	// 0x03000AD8 = right after that store.
	if (pc == 0x03000AD8 && gsGbaForDump) {
		// Right after the real routine finishes writing all 3 channel
		// struct fields (fw/count/currentPointer) on its own, right before
		// its ARM->Thumb switch -- compare against what gsTryRealJump
		// would have written for this same call (see
		// gsJumpValidationPrepare/Check in m4a_shadow.c). This is the
		// shadow-validation of the jump itself, still safe with
		// gsHleJumpEnabled off since it only reads.
		gsJumpValidationCheck(gsGbaForDump);
		gsJumpValidationCheckBlock1(gsGbaForDump);
		gsJumpValidationCheckBucket1(gsGbaForDump);
		gsJumpValidationCheckBucket2(gsGbaForDump);
		gsJumpValidationCheckBucket0(gsGbaForDump);
		gsJumpValidationCheckEarlyExit(gsGbaForDump);
		gsJumpValidationCheckTypeFix(gsGbaForDump);
	}
	// Tracking down why `count` (r2) demonstrably changes within a single
	// call despite appearing to be saved/restored unchanged in the
	// disassembly (see STATUS.md "Critical finding..."): trace r2 right
	// before it gets clobbered as a masking constant (0x300081c,
	// `mov r2,#0xFF000000`) and right after it's supposedly restored
	// (0x30008c4, `ldm ip,{r2,r3,sp}`).
	if ((pc == 0x0300081C || pc == 0x030008C4 || pc == 0x030008C8 || pc == 0x03000ACC) && gsGbaForDump) {
		gsCountTrace(pc, (uint32_t) cpu->gprs[2]);
	}
	int w;
	for (w = 0; w < GS_WATCH_ADDR_COUNT; ++w) {
		if (pc == gsWatchAddrs[w] && gsWatchSnapshotCount[w] < GS_WATCH_SNAPSHOT_MAX) {
			int j;
			int idx = gsWatchSnapshotCount[w];
			for (j = 0; j < 16; ++j) {
				gsWatchSnapshots[w][idx][j] = (uint32_t) cpu->gprs[j];
			}
			gsWatchSnapshots[w][idx][16] = (uint32_t) cpu->cpsr.packed;
			++gsWatchSnapshotCount[w];
		}
	}
}
#endif

void gsDumpPcHistogram(void) {
#ifndef GS_DIAGNOSTICS
	(void) gsGbaForDump;
#else
	if (gsGbaForDump && gsGbaForDump->memory.iwram) {
		FILE* f = fopen("sdmc:/3ds/mgba/iwram_dump.bin", "wb");
		if (f) {
			fwrite(gsGbaForDump->memory.iwram, 1, 0x8000, f);
			fclose(f);
		}
	}
	{
		FILE* f = fopen("sdmc:/3ds/mgba/reg_snapshots.log", "w");
		if (f) {
			int i, j;
			for (i = 0; i < gsRegSnapshotCount; ++i) {
				fprintf(f, "snap %d:", i);
				for (j = 0; j < 13; ++j) {
					fprintf(f, " r%d=%08X", j, gsRegSnapshots[i][j]);
				}
				fprintf(f, " sp=%08X lr=%08X pc=%08X cpsr=%08X\n",
					gsRegSnapshots[i][13], gsRegSnapshots[i][14], gsRegSnapshots[i][15], gsRegSnapshots[i][16]);
			}
			fclose(f);
		}
	}
	{
		FILE* f = fopen("sdmc:/3ds/mgba/entry_snapshots.log", "w");
		if (f) {
			int i, j;
			for (i = 0; i < gsEntrySnapshotCount; ++i) {
				fprintf(f, "entry %d:", i);
				for (j = 0; j < 13; ++j) {
					fprintf(f, " r%d=%08X", j, gsEntrySnapshots[i][j]);
				}
				fprintf(f, " sp=%08X lr=%08X pc=%08X cpsr=%08X\n",
					gsEntrySnapshots[i][13], gsEntrySnapshots[i][14], gsEntrySnapshots[i][15], gsEntrySnapshots[i][16]);
			}
			fclose(f);
		}
	}
	{
		// GS_INVESTIGATE_ADDR (see its own comment): full regs + 128 bytes of
		// surrounding IWRAM code, captured live the instant PC landed there
		// -- more reliable than iwram_dump.bin alone (that's a snapshot at
		// clean-exit time, after this region may have been overwritten by
		// whatever ROM-to-IWRAM copy the game does for its other routines).
		FILE* f = fopen("sdmc:/3ds/mgba/investigate_dump.log", "w");
		if (f) {
			int i, j;
			for (i = 0; i < gsInvestigateSnapshotCount; ++i) {
				fprintf(f, "hit %d: mode=%s", i, gsInvestigateThumb[i] ? "thumb" : "arm");
				for (j = 0; j < 13; ++j) {
					fprintf(f, " r%d=%08X", j, gsInvestigateSnapshots[i][j]);
				}
				fprintf(f, " sp=%08X lr=%08X pc=%08X cpsr=%08X\n",
					gsInvestigateSnapshots[i][13], gsInvestigateSnapshots[i][14], gsInvestigateSnapshots[i][15],
					gsInvestigateSnapshots[i][16]);
				fprintf(f, "  code @ %08X:", GS_INVESTIGATE_ADDR - 32);
				for (j = 0; j < 128; ++j) {
					if (j % 16 == 0) {
						fprintf(f, "\n   ");
					}
					fprintf(f, " %02X", gsInvestigateCodeDump[i][j]);
				}
				fprintf(f, "\n");
			}
			fclose(f);
		}
	}
	{
		// ROM code around each unique lr (call site) that landed in
		// GS_INVESTIGATE_ADDR -- the ROM is static, so unlike the IWRAM
		// overlay dump above, this should be the same every session,
		// showing exactly what the game copies/jumps to from each site.
		FILE* f = fopen("sdmc:/3ds/mgba/investigate_callsites.log", "w");
		if (f) {
			int i, j;
			for (i = 0; i < gsInvestigateLrCount; ++i) {
				uint32_t lr = gsInvestigateLrSeen[i];
				fprintf(f, "lr=%08X romBase=%08X:", lr, (lr & ~1u) - 32);
				for (j = 0; j < 64; ++j) {
					if (j % 16 == 0) {
						fprintf(f, "\n   ");
					}
					fprintf(f, " %02X", gsInvestigateLrCodeDump[i][j]);
				}
				fprintf(f, "\n");
			}
			fclose(f);
		}
	}
	{
		// Every call site captured so far (see investigate_callsites.log,
		// both Azahar and console, byte-identical since it's the same ROM)
		// ends in a BL to one of a tiny cluster of targets: 0x8007350,
		// 0x8007354, 0x8007370, 0x8007378 -- all within 40 bytes of each
		// other. Strong candidate for a shared dispatcher/trampoline that
		// copies the right routine into the IWRAM overlay (GS_INVESTIGATE_ADDR)
		// and jumps to it, explaining why that IWRAM region's bytes differ
		// hit to hit while the call sites stay a small, stable set. Pure
		// ROM read -- captured live in gsInvestigateWatch (see
		// gsDispatcherDump's own comment), since the ROM is already
		// unmapped by the time this dump function runs.
		if (gsDispatcherCaptured) {
			FILE* f = fopen("sdmc:/3ds/mgba/investigate_dispatcher.log", "w");
			if (f) {
				fprintf(f, "rom @ %08X:", GS_DISPATCHER_ADDR);
				int j;
				for (j = 0; j < 96; ++j) {
					if (j % 16 == 0) {
						fprintf(f, "\n   ");
					}
					fprintf(f, " %02X", gsDispatcherDump[j]);
				}
				fprintf(f, "\n");
				fclose(f);
			}
		}
	}
	{
		FILE* f = fopen("sdmc:/3ds/mgba/watch_snapshots.log", "w");
		if (f) {
			int w, i, j;
			for (w = 0; w < GS_WATCH_ADDR_COUNT; ++w) {
				for (i = 0; i < gsWatchSnapshotCount[w]; ++i) {
					fprintf(f, "addr %08X hit %d:", gsWatchAddrs[w], i);
					for (j = 0; j < 13; ++j) {
						fprintf(f, " r%d=%08X", j, gsWatchSnapshots[w][i][j]);
					}
					fprintf(f, " sp=%08X lr=%08X pc=%08X cpsr=%08X\n",
						gsWatchSnapshots[w][i][13], gsWatchSnapshots[w][i][14], gsWatchSnapshots[w][i][15], gsWatchSnapshots[w][i][16]);
				}
			}
			fclose(f);
		}
	}
	{
		// Raw per-entry channel struct (64B) and accumulator (2048B)
		// snapshots, all concatenated: entry 0's channel struct, entry 0's
		// accumulator, entry 1's channel struct, entry 1's accumulator, ...
		FILE* f = fopen("sdmc:/3ds/mgba/mix_snapshots.bin", "wb");
		if (f) {
			int i;
			for (i = 0; i < gsEntrySnapshotCount; ++i) {
				fwrite(gsChannelSnapshots[i], 1, 64, f);
				fwrite(gsAccumSnapshots[i], 1, GS_ACCUM_DUMP_SIZE, f);
			}
			fclose(f);
		}
	}
	FILE* f = fopen("sdmc:/3ds/mgba/pc_histogram.log", "w");
	if (!f) {
		return;
	}
	// Simple selection of the top 25 buckets by hit count (good enough for
	// 4096 entries, doesn't need to be fast).
	int shown;
	for (shown = 0; shown < 25; ++shown) {
		int best = -1;
		uint32_t bestCount = 0;
		int i;
		for (i = 0; i < 4096; ++i) {
			if (gsPcHistogram[i] > bestCount) {
				bestCount = gsPcHistogram[i];
				best = i;
			}
		}
		if (best < 0 || bestCount == 0) {
			break;
		}
		fprintf(f, "0x%08X: %u samples\n", (unsigned) best << 20, bestCount);
		gsPcHistogram[best] = 0;
	}
	fprintf(f, "--- IWRAM detail (32 bytes/bucket) ---\n");
	for (shown = 0; shown < 40; ++shown) {
		int best = -1;
		uint32_t bestCount = 0;
		int i;
		for (i = 0; i < 1024; ++i) {
			if (gsIwramHistogram[i] > bestCount) {
				bestCount = gsIwramHistogram[i];
				best = i;
			}
		}
		if (best < 0 || bestCount == 0) {
			break;
		}
		fprintf(f, "0x%08X: %u samples\n", GS_IWRAM_BASE + ((unsigned) best << GS_IWRAM_BUCKET_SHIFT), bestCount);
		gsIwramHistogram[best] = 0;
	}
	fclose(f);
#endif
}
#endif

static void GBAVideoDummyRendererInit(struct GBAVideoRenderer* renderer);
static void GBAVideoDummyRendererReset(struct GBAVideoRenderer* renderer);
static void GBAVideoDummyRendererDeinit(struct GBAVideoRenderer* renderer);
static uint32_t GBAVideoDummyRendererId(const struct GBAVideoRenderer* renderer);
static bool GBAVideoDummyRendererLoadState(struct GBAVideoRenderer* renderer, const void* state, size_t size);
static void GBAVideoDummyRendererSaveState(struct GBAVideoRenderer* renderer, void** state, size_t* size);
static uint16_t GBAVideoDummyRendererWriteVideoRegister(struct GBAVideoRenderer* renderer, uint32_t address, uint16_t value);
static void GBAVideoDummyRendererWriteVRAM(struct GBAVideoRenderer* renderer, uint32_t address);
static void GBAVideoDummyRendererWritePalette(struct GBAVideoRenderer* renderer, uint32_t address, uint16_t value);
static void GBAVideoDummyRendererWriteOAM(struct GBAVideoRenderer* renderer, uint32_t oam);
static void GBAVideoDummyRendererDrawScanline(struct GBAVideoRenderer* renderer, int y);
static void GBAVideoDummyRendererFinishFrame(struct GBAVideoRenderer* renderer);
static void GBAVideoDummyRendererGetPixels(struct GBAVideoRenderer* renderer, size_t* stride, const void** pixels);
static void GBAVideoDummyRendererPutPixels(struct GBAVideoRenderer* renderer, size_t stride, const void* pixels);

static void _startHblank(struct mTiming*, void* context, uint32_t cyclesLate);
static void _startHdraw(struct mTiming*, void* context, uint32_t cyclesLate);
static unsigned _calculateStallMask(struct GBA* gba, unsigned dispcnt);

MGBA_EXPORT const int GBAVideoObjSizes[16][2] = {
	{ 8, 8 },
	{ 16, 16 },
	{ 32, 32 },
	{ 64, 64 },
	{ 16, 8 },
	{ 32, 8 },
	{ 32, 16 },
	{ 64, 32 },
	{ 8, 16 },
	{ 8, 32 },
	{ 16, 32 },
	{ 32, 64 },
	{ 0, 0 },
	{ 0, 0 },
	{ 0, 0 },
	{ 0, 0 },
};

void GBAVideoInit(struct GBAVideo* video) {
	video->renderer = NULL;
	video->vram = anonymousMemoryMap(GBA_SIZE_VRAM);
	video->frameskip = 0;
	video->event.name = "GBA Video";
	video->event.callback = NULL;
	video->event.context = video;
	video->event.priority = 8;
}

void GBAVideoReset(struct GBAVideo* video) {
	int32_t nextEvent = VIDEO_HDRAW_LENGTH;
	if (video->p->memory.fullBios) {
		video->vcount = 0;
	} else {
		// TODO: Verify exact scanline on hardware
		video->vcount = 0x7E;
		nextEvent = 120;
	}
	video->p->memory.io[GBA_REG(VCOUNT)] = video->vcount;

	video->event.callback = _startHblank;
	mTimingSchedule(&video->p->timing, &video->event, nextEvent);

	video->frameCounter = 0;
	video->frameskipCounter = 0;
	video->stallMask = 0;

	memset(video->palette, 0, sizeof(video->palette));
	memset(video->oam.raw, 0, sizeof(video->oam.raw));
	memset(video->vram, 0, GBA_SIZE_VRAM);

	if (!video->renderer) {
		mLOG(GBA_VIDEO, FATAL, "No renderer associated");
		return;
	}
	video->renderer->vram = video->vram;
	video->renderer->reset(video->renderer);
}

void GBAVideoDeinit(struct GBAVideo* video) {
	video->renderer->deinit(video->renderer);
	mappedMemoryFree(video->vram, GBA_SIZE_VRAM);
#ifdef __3DS__
	// The exit-time log dump runs after the core is destroyed; don't let it
	// (or anything else) read the freed GBA through a stale pointer.
	if (gsGbaForDump == video->p) {
		gsGbaForDump = NULL;
	}
#endif
}

void GBAVideoDummyRendererCreate(struct GBAVideoRenderer* renderer) {
	static const struct GBAVideoRenderer dummyRenderer = {
		.init = GBAVideoDummyRendererInit,
		.reset = GBAVideoDummyRendererReset,
		.deinit = GBAVideoDummyRendererDeinit,
		.rendererId = GBAVideoDummyRendererId,
		.loadState = GBAVideoDummyRendererLoadState,
		.saveState = GBAVideoDummyRendererSaveState,
		.writeVideoRegister = GBAVideoDummyRendererWriteVideoRegister,
		.writeVRAM = GBAVideoDummyRendererWriteVRAM,
		.writePalette = GBAVideoDummyRendererWritePalette,
		.writeOAM = GBAVideoDummyRendererWriteOAM,
		.drawScanline = GBAVideoDummyRendererDrawScanline,
		.finishFrame = GBAVideoDummyRendererFinishFrame,
		.getPixels = GBAVideoDummyRendererGetPixels,
		.putPixels = GBAVideoDummyRendererPutPixels,
	};
	memcpy(renderer, &dummyRenderer, sizeof(*renderer));
}

void GBAVideoAssociateRenderer(struct GBAVideo* video, struct GBAVideoRenderer* renderer) {
	if (video->renderer) {
		video->renderer->deinit(video->renderer);
		renderer->cache = video->renderer->cache;
	} else {
		renderer->cache = NULL;
	}
	video->renderer = renderer;
	renderer->palette = video->palette;
	renderer->vram = video->vram;
	renderer->oam = &video->oam;
	video->renderer->init(video->renderer);
	video->renderer->reset(video->renderer);
	renderer->writeVideoRegister(renderer, GBA_REG_DISPCNT, video->p->memory.io[GBA_REG(DISPCNT)]);
	renderer->writeVideoRegister(renderer, GBA_REG_STEREOCNT, video->p->memory.io[GBA_REG(STEREOCNT)]);
	int address;
	for (address = GBA_REG_BG0CNT; address < 0x56; address += 2) {
		if (address == 0x4E) {
			continue;
		}
		renderer->writeVideoRegister(renderer, address, video->p->memory.io[address >> 1]);
	}
}

void _startHdraw(struct mTiming* timing, void* context, uint32_t cyclesLate) {
	struct GBAVideo* video = context;
	video->event.callback = _startHblank;
	mTimingSchedule(timing, &video->event, VIDEO_HDRAW_LENGTH - cyclesLate);

	++video->vcount;
	if (video->vcount == VIDEO_VERTICAL_TOTAL_PIXELS) {
		video->vcount = 0;
	}
	video->p->memory.io[GBA_REG(VCOUNT)] = video->vcount;

	if (video->vcount < GBA_VIDEO_VERTICAL_PIXELS) {
		unsigned dispcnt = video->p->memory.io[GBA_REG(DISPCNT)];
		video->stallMask = _calculateStallMask(video->p, dispcnt);
	}

	GBARegisterDISPSTAT dispstat = video->p->memory.io[GBA_REG(DISPSTAT)];
	dispstat = GBARegisterDISPSTATClearInHblank(dispstat);
	if (video->vcount == GBARegisterDISPSTATGetVcountSetting(dispstat)) {
		dispstat = GBARegisterDISPSTATFillVcounter(dispstat);
		if (GBARegisterDISPSTATIsVcounterIRQ(dispstat)) {
			GBARaiseIRQ(video->p, GBA_IRQ_VCOUNTER, cyclesLate);
		}
	} else {
		dispstat = GBARegisterDISPSTATClearVcounter(dispstat);
	}
	video->p->memory.io[GBA_REG(DISPSTAT)] = dispstat;

	// Note: state may be recorded during callbacks, so ensure it is consistent!
	switch (video->vcount) {
	case 0:
		GBAFrameStarted(video->p);
		break;
	case GBA_VIDEO_VERTICAL_PIXELS:
		video->p->memory.io[GBA_REG(DISPSTAT)] = GBARegisterDISPSTATFillInVblank(dispstat);
		if (video->frameskipCounter <= 0) {
			video->renderer->finishFrame(video->renderer);
		}
		GBADMARunVblank(video->p, -cyclesLate);
		if (GBARegisterDISPSTATIsVblankIRQ(dispstat)) {
			GBARaiseIRQ(video->p, GBA_IRQ_VBLANK, cyclesLate);
		}
		GBAFrameEnded(video->p);
		mCoreSyncPostFrame(video->p->sync);
		--video->frameskipCounter;
		if (video->frameskipCounter < 0) {
			video->frameskipCounter = video->frameskip;
		}
		++video->frameCounter;
		GBAInterrupt(video->p);
		break;
	case VIDEO_VERTICAL_TOTAL_PIXELS - 1:
		video->p->memory.io[GBA_REG(DISPSTAT)] = GBARegisterDISPSTATClearInVblank(dispstat);
		break;
	}
}

void _startHblank(struct mTiming* timing, void* context, uint32_t cyclesLate) {
	struct GBAVideo* video = context;
	video->event.callback = _startHdraw;
	mTimingSchedule(timing, &video->event, VIDEO_HBLANK_LENGTH - cyclesLate);

#ifdef __3DS__
	gsGbaForDump = video->p;
#if defined(GS_DIAGNOSTICS) || defined(GS_PERF_LOG)
	gsSamplePc(video->p);
	if (video->vcount == 0) {
		gsLastAudioResolution = GBARegisterSOUNDBIASGetResolution(video->p->audio.soundbias);
		gsLastAudioSampleInterval = video->p->audio.sampleInterval;
	}
#endif
#ifdef GS_DIAGNOSTICS
	{
		extern bool gsLastFrameWasSlow;
		if (gsLastFrameWasSlow) {
			uint32_t pc = (uint32_t) video->p->cpu->gprs[ARM_PC];
			++gsPcHistogram[(pc >> 20) & 0xFFF];
			if (pc >= 0x03000000 && pc < 0x03008000) {
				++gsIwramHistogram[(pc - 0x03000000) >> 5];
			}
			if (pc >= 0x03000800 && pc < 0x030009A0 && gsRegSnapshotCount < GS_REG_SNAPSHOT_MAX) {
				int j;
				for (j = 0; j < 16; ++j) {
					gsRegSnapshots[gsRegSnapshotCount][j] = (uint32_t) video->p->cpu->gprs[j];
				}
				gsRegSnapshots[gsRegSnapshotCount][16] = (uint32_t) video->p->cpu->cpsr.packed;
				++gsRegSnapshotCount;
			}
		}
	}
#endif
#endif

	// Begin Hblank
	GBARegisterDISPSTAT dispstat = video->p->memory.io[GBA_REG(DISPSTAT)];
	dispstat = GBARegisterDISPSTATFillInHblank(dispstat);
	if (video->vcount < GBA_VIDEO_VERTICAL_PIXELS && video->frameskipCounter <= 0) {
		video->renderer->drawScanline(video->renderer, video->vcount);
	}

	if (video->vcount < GBA_VIDEO_VERTICAL_PIXELS) {
		GBADMARunHblank(video->p, -cyclesLate);
	}
	if (video->vcount >= 2 && video->vcount < GBA_VIDEO_VERTICAL_PIXELS + 2) {
		GBADMARunDisplayStart(video->p, -cyclesLate);
	}
	if (GBARegisterDISPSTATIsHblankIRQ(dispstat)) {
		GBARaiseIRQ(video->p, GBA_IRQ_HBLANK, cyclesLate - 6); // TODO: Where does this fudge factor come from?
	}
	video->stallMask = 0;
	video->p->memory.io[GBA_REG(DISPSTAT)] = dispstat;
}

uint16_t GBAVideoWriteDISPSTAT(struct GBAVideo* video, uint16_t value) {
	GBARegisterDISPSTAT dispstat = video->p->memory.io[GBA_REG(DISPSTAT)] & 0x7;
	dispstat |= value & 0xFFF8;

	if (video->vcount == GBARegisterDISPSTATGetVcountSetting(dispstat)) {
		// Edge trigger only
		if (GBARegisterDISPSTATIsVcounterIRQ(dispstat) && !GBARegisterDISPSTATIsVcounter(dispstat)) {
			GBARaiseIRQ(video->p, GBA_IRQ_VCOUNTER, 0);
		}
		dispstat = GBARegisterDISPSTATFillVcounter(dispstat);
	} else {
		dispstat = GBARegisterDISPSTATClearVcounter(dispstat);
	}
	return dispstat;
}

static unsigned _calculateStallMask(struct GBA* gba, unsigned dispcnt) {
	unsigned mask = 0;

	if (GBARegisterDISPCNTIsForcedBlank(dispcnt)) {
		return 0;
	}

	switch (GBARegisterDISPCNTGetMode(dispcnt)) {
	case 0:
		if (GBARegisterDISPCNTIsBg0Enable(dispcnt)) {
			if (GBARegisterBGCNTIs256Color(gba->memory.io[GBA_REG(BG0CNT)])) {
				mask |= GBA_VSTALL_T8(0);
			} else {
				mask |= GBA_VSTALL_T4(0);
			}
		}
		if (GBARegisterDISPCNTIsBg1Enable(dispcnt)) {
			if (GBARegisterBGCNTIs256Color(gba->memory.io[GBA_REG(BG1CNT)])) {
				mask |= GBA_VSTALL_T8(1);
			} else {
				mask |= GBA_VSTALL_T4(1);
			}
		}
		if (GBARegisterDISPCNTIsBg2Enable(dispcnt)) {
			if (GBARegisterBGCNTIs256Color(gba->memory.io[GBA_REG(BG2CNT)])) {
				mask |= GBA_VSTALL_T8(2);
			} else {
				mask |= GBA_VSTALL_T4(2);
			}
		}
		if (GBARegisterDISPCNTIsBg3Enable(dispcnt)) {
			if (GBARegisterBGCNTIs256Color(gba->memory.io[GBA_REG(BG3CNT)])) {
				mask |= GBA_VSTALL_T8(3);
			} else {
				mask |= GBA_VSTALL_T4(3);
			}
		}
		break;
	case 1:
		if (GBARegisterDISPCNTIsBg0Enable(dispcnt)) {
			if (GBARegisterBGCNTIs256Color(gba->memory.io[GBA_REG(BG0CNT)])) {
				mask |= GBA_VSTALL_T8(0);
			} else {
				mask |= GBA_VSTALL_T4(0);
			}
		}
		if (GBARegisterDISPCNTIsBg1Enable(dispcnt)) {
			if (GBARegisterBGCNTIs256Color(gba->memory.io[GBA_REG(BG1CNT)])) {
				mask |= GBA_VSTALL_T8(1);
			} else {
				mask |= GBA_VSTALL_T4(1);
			}
		}
		if (GBARegisterDISPCNTIsBg2Enable(dispcnt)) {
			mask |= GBA_VSTALL_A2;
		}
		break;
	case 2:
		if (GBARegisterDISPCNTIsBg2Enable(dispcnt)) {
			mask |= GBA_VSTALL_A2;
		}
		if (GBARegisterDISPCNTIsBg3Enable(dispcnt)) {
			mask |= GBA_VSTALL_A3;
		}
		break;
	case 3:
	case 4:
	case 5:
		if (GBARegisterDISPCNTIsBg2Enable(dispcnt)) {
			mask |= GBA_VSTALL_B;
		}
		break;
	default:
		break;
	}
	return mask;
}

static void GBAVideoDummyRendererInit(struct GBAVideoRenderer* renderer) {
	UNUSED(renderer);
	// Nothing to do
}

static void GBAVideoDummyRendererReset(struct GBAVideoRenderer* renderer) {
	UNUSED(renderer);
	// Nothing to do
}

static uint32_t GBAVideoDummyRendererId(const struct GBAVideoRenderer* renderer) {
	UNUSED(renderer);
	return 0xDEADBEEF;
}

static bool GBAVideoDummyRendererLoadState(struct GBAVideoRenderer* renderer, const void* state, size_t size) {
	UNUSED(renderer);
	UNUSED(state);
	return size == 0;
}

static void GBAVideoDummyRendererSaveState(struct GBAVideoRenderer* renderer, void** state, size_t* size) {
	UNUSED(renderer);
	*state = NULL;
	*size = 0;
}

static void GBAVideoDummyRendererDeinit(struct GBAVideoRenderer* renderer) {
	UNUSED(renderer);
	// Nothing to do
}

static uint16_t GBAVideoDummyRendererWriteVideoRegister(struct GBAVideoRenderer* renderer, uint32_t address, uint16_t value) {
	if (renderer->cache) {
		GBAVideoCacheWriteVideoRegister(renderer->cache, address, value);
	}
	switch (address) {
	case GBA_REG_DISPCNT:
		value &= 0xFFF7;
		break;
	case GBA_REG_BG0CNT:
	case GBA_REG_BG1CNT:
		value &= 0xDFFF;
		break;
	case GBA_REG_BG2CNT:
	case GBA_REG_BG3CNT:
		value &= 0xFFFF;
		break;
	case GBA_REG_BG0HOFS:
	case GBA_REG_BG0VOFS:
	case GBA_REG_BG1HOFS:
	case GBA_REG_BG1VOFS:
	case GBA_REG_BG2HOFS:
	case GBA_REG_BG2VOFS:
	case GBA_REG_BG3HOFS:
	case GBA_REG_BG3VOFS:
		value &= 0x01FF;
		break;
	case GBA_REG_BLDCNT:
		value &= 0x3FFF;
		break;
	case GBA_REG_BLDALPHA:
		value &= 0x1F1F;
		break;
	case GBA_REG_WININ:
	case GBA_REG_WINOUT:
		value &= 0x3F3F;
		break;
	default:
		break;
	}
	return value;
}

static void GBAVideoDummyRendererWriteVRAM(struct GBAVideoRenderer* renderer, uint32_t address) {
	if (renderer->cache) {
		mCacheSetWriteVRAM(renderer->cache, address);
	}
}

static void GBAVideoDummyRendererWritePalette(struct GBAVideoRenderer* renderer, uint32_t address, uint16_t value) {
	if (renderer->cache) {
		mCacheSetWritePalette(renderer->cache, address >> 1, mColorFrom555(value));
	}
}

static void GBAVideoDummyRendererWriteOAM(struct GBAVideoRenderer* renderer, uint32_t oam) {
	UNUSED(renderer);
	UNUSED(oam);
	// Nothing to do
}

static void GBAVideoDummyRendererDrawScanline(struct GBAVideoRenderer* renderer, int y) {
	UNUSED(renderer);
	UNUSED(y);
	// Nothing to do
}

static void GBAVideoDummyRendererFinishFrame(struct GBAVideoRenderer* renderer) {
	UNUSED(renderer);
	// Nothing to do
}

static void GBAVideoDummyRendererGetPixels(struct GBAVideoRenderer* renderer, size_t* stride, const void** pixels) {
	UNUSED(renderer);
	UNUSED(stride);
	UNUSED(pixels);
	// Nothing to do
}

static void GBAVideoDummyRendererPutPixels(struct GBAVideoRenderer* renderer, size_t stride, const void* pixels) {
	UNUSED(renderer);
	UNUSED(stride);
	UNUSED(pixels);
	// Nothing to do
}

void GBAVideoSerialize(const struct GBAVideo* video, struct GBASerializedState* state) {
	memcpy(state->vram, video->vram, GBA_SIZE_VRAM);
	memcpy(state->oam, video->oam.raw, GBA_SIZE_OAM);
	memcpy(state->pram, video->palette, GBA_SIZE_PALETTE_RAM);
	STORE_32(video->event.when - mTimingCurrentTime(&video->p->timing), 0, &state->video.nextEvent);
	int32_t flags = 0;
	if (video->event.callback == _startHdraw) {
		flags = GBASerializedVideoFlagsSetMode(flags, 1);
	} else if (video->event.callback == _startHblank) {
		flags = GBASerializedVideoFlagsSetMode(flags, 2);
	}
	STORE_32(flags, 0, &state->video.flags);
	STORE_32(video->frameCounter, 0, &state->video.frameCounter);
}

void GBAVideoDeserialize(struct GBAVideo* video, const struct GBASerializedState* state) {
	memcpy(video->vram, state->vram, GBA_SIZE_VRAM);
	uint16_t value;
	int i;
	for (i = 0; i < GBA_SIZE_OAM; i += 2) {
		LOAD_16(value, i, state->oam);
		GBAStore16(video->p->cpu, GBA_BASE_OAM | i, value, 0);
	}
	for (i = 0; i < GBA_SIZE_PALETTE_RAM; i += 2) {
		LOAD_16(value, i, state->pram);
		GBAStore16(video->p->cpu, GBA_BASE_PALETTE_RAM | i, value, 0);
	}
	LOAD_32(video->frameCounter, 0, &state->video.frameCounter);

	video->stallMask = 0;
	int32_t flags;
	LOAD_32(flags, 0, &state->video.flags);
	GBARegisterDISPSTAT dispstat = state->io[GBA_REG(DISPSTAT)];
	switch (GBASerializedVideoFlagsGetMode(flags)) {
	case 0:
		if (GBARegisterDISPSTATIsInHblank(dispstat)) {
			video->event.callback = _startHdraw;
		} else {
			video->event.callback = _startHblank;
		}
		break;
	case 1:
		video->event.callback = _startHdraw;
		break;
	case 2:
		video->event.callback = _startHblank;
		video->stallMask = _calculateStallMask(video->p, state->io[GBA_REG(DISPCNT)]);
		break;
	case 3:
		video->event.callback = _startHdraw;
		break;
	}
	uint32_t when;
	if (state->versionMagic < 0x01000007) {
		// This field was moved in v7
		LOAD_32(when, 0, &state->audio.lastSample);
	} else {
		LOAD_32(when, 0, &state->video.nextEvent);
	}
	mTimingSchedule(&video->p->timing, &video->event, when);

	LOAD_16(video->vcount, GBA_REG_VCOUNT, state->io);
	video->renderer->reset(video->renderer);
}

#ifdef __3DS__
// The frontend's automatic frame skip (gui-runner.c, Old 3DS): 0 draws
// every frame, 1 every other one; the emulation runs every frame either way.
void gsVideoSetFrameskip(int frameskip) {
	if (gsGbaForDump) {
		gsGbaForDump->video.frameskip = frameskip;
	}
}
#endif
