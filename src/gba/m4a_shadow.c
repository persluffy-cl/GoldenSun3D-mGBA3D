/* Shadow-validation (always) and an optional real HLE jump (gated behind
 * gsHleJumpEnabled, OFF BY DEFAULT) for Golden Sun's hand-optimized audio
 * mixer.
 *
 * With the jump disabled -- the only state this has ever shipped in --
 * this NEVER produces real audio output; everything below only reads game
 * state and compares predictions against what the real interpreter
 * actually did. gsTryRealJump (see its own comment) is the one function
 * that, when explicitly enabled, writes to real IWRAM and redirects the
 * real CPU -- do not flip that flag on without having shadow-validated the
 * jump itself first, the same way gsFastPredict was validated before
 * gsComputeEligibility was trusted, and gsComputeEligibility before this.
 *
 * Earlier attempts hand-translated
 * the confirmed ARM instructions into C by reasoning about their meaning --
 * that approach found 3 real bugs in 2 rounds (an operator-precedence bit
 * mask, a comparison-timing bug, and a missed interaction between a
 * conditional and an unconditional instruction sharing a register). Hand
 * translation of hand-optimized, condition-heavy ARM code turned out to be
 * too error-prone to trust.
 *
 * This version instead REUSES mGBA's own, already-correct ARM instruction
 * implementations (`_armTable`, from src/arm/isa-arm.c) by constructing a
 * small isolated ARMCore with its own fake memory backend: IWRAM reads and
 * writes go to a local scratch copy (so the real emulator is never
 * touched), ROM/EWRAM reads pass through read-only to the real cartridge/
 * work RAM (never written), and anything else is a harmless no-op. We seed
 * this fake core with the exact register snapshot captured at the real
 * entry point (PC == 0x03000728, see STATUS.md) and single-step it with
 * mGBA's own instruction dispatch until it reaches the real exit point
 * (0x03000970) or something goes further than we can safely model, then
 * compare the scratch accumulator against what the real interpreted
 * execution actually produced at that same exit point.
 */
#ifdef __3DS__
#include <mgba/internal/gba/gba.h>
#include <mgba/internal/arm/arm.h>
#include <mgba/internal/arm/isa-arm.h>
#include <mgba/internal/arm/isa-inlines.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>

#define GS_SHADOW_SAMPLES 352
// Bumped from 64 for the landmarks=07 investigation -- need many real FAST
// PORT vs armTable samples of the (previously always-skipped) 0x07 case,
// and 64 slots proved too easy to exhaust on skipped/disqualified calls
// alone. This is regular FCRAM heap (int32_t[GS_SHADOW_SAMPLES] per slot,
// a few KB each), not the tight VRAM budget that caused the 3D rendering
// crashes earlier -- plenty of headroom. Revert toward 64 once this
// investigation concludes, this is diagnostic-only either way.
// Bumped further for the type&0x40 (looping channel) investigation --
// GS_SHADOW_MAX=300 was being exhausted by other channel types before ever
// reaching one of the type40 channels (0 type40RUN/type40ESCAPE log hits
// despite type48 declines dominating the real-jump decline breakdown).
// Each slot is ~2.9KB (two 352-int32 arrays + small extras), so 1200 slots
// is ~3.5MB of regular FCRAM heap -- not the tight VRAM budget that caused
// the earlier 3D-rendering crashes, plenty of headroom on New3DS.
#define GS_SHADOW_MAX 1200
#define GS_ENTRY_PC 0x03000728
#define GS_EXIT_PC 0x03000970
// CORRECTED (2026-10-17): 4000 was calibrated for the single-batch common
// case (~352*4 inner-loop instructions plus setup). The early-exit/
// loop-restart investigation found real calls with entryCount far exceeding
// one batch's capacity (r0v), which must loop back and process MULTIPLE
// batches sequentially -- gsShadowRun was silently failing for ALL of these
// (confirmed via `*stepsOut` only ever being written on the success path,
// never on any bail-out, making the caller's "steps=0" default misleading;
// the real failure was GS_MAX_STEPS exhaustion, not an immediate bail).
// Raised generously for this investigation; shadow-only, never touches real
// memory, so the extra re-simulation cost is safe.
#define GS_MAX_STEPS 20000

// Master switch for ALL shadow-validation/diagnostic work (logging, the
// periodic SD-card log dump, the instruction-stepping replay, the
// jump-validation prepare/check pair, the multi-point PC watch). Does NOT
// affect gsHleJumpEnabled or gsTryRealJump itself -- the real HLE jump
// keeps running exactly the same either way. This exists purely to produce
// a "clean" perf-test build: with diagnostics off, nothing here writes to
// the SD card or does any extra per-call bookkeeping, so gsCoreMs reflects
// only the real jump + normal interpreter, not our own instrumentation.
// Flip to false and rebuild for that clean build; true is the normal dev
// build (full logs, same as every build so far this session).
// GS_HLE_SHADOW_ONLY (diagnostics A/B): every real jump starts disabled, so
// each mixer call runs interpreted and the jump validations compare it.
#ifdef GS_HLE_SHADOW_ONLY
#define GS_HLE_JUMP_DEFAULT false
#else
#define GS_HLE_JUMP_DEFAULT true
#endif
// Which real-jump paths are on (bit 0 full, 1 block1, 2 bucket1, 3 typefix,
// 4 bucket2, 5 bucket0, 6 early-exit), to bisect a misbehaving path.
#ifndef GS_HLE_PATH_MASK
// Early-exit (bit 6) is off: its pointer write-back still uses the old
// "unchanged" rule, which is wrong (see video.c, 0x03000AD8), and it is
// rarely taken anyway.
// Block1 keeps its "pointer unchanged" rule: re-checked after the store
// on the map state, 1518/1518 exact.
#define GS_HLE_PATH_MASK 0x3F
#endif

bool gsShadowDiagnosticsEnabled = true;

// Cheap, uncapped live counters (2026-10-18) -- see their increment site in
// gsFastPredict for why: measuring how often the r2count==0 early-exit
// sub-case actually happens in real play, before deciding whether it's
// worth reverse-engineering (it's not the idle/silent case it looked like).
int gsEarlyExitZeroLiveCount = 0;
int gsEarlyExitPartialLiveCount = 0;

#ifdef GS_DIAGNOSTICS
static int32_t gsShadowPredicted[GS_SHADOW_MAX][GS_SHADOW_SAMPLES];
static int32_t gsShadowBefore[GS_SHADOW_MAX][GS_SHADOW_SAMPLES];
static uint32_t gsShadowEntryRegs[GS_SHADOW_MAX][13];
static uint32_t gsShadowLandmarks[GS_SHADOW_MAX];
static uint32_t gsShadowMixBase[GS_SHADOW_MAX];
static bool gsShadowValid[GS_SHADOW_MAX];
static int gsShadowCount = 0;
static int gsShadowPending = -1;

static int gsShadowMatchCount = 0;
static int gsShadowMismatchCount = 0;
static int gsShadowSkippedCount = 0;
static int gsFastMatchCount = 0;
static int gsFastMismatchCount = 0;
static int gsFastSkippedCount = 0;
// Breaking the FAST PORT vs armTable comparison down by which landmarks path
// this call actually took, specifically to find out whether the existing
// gsMediumOrHighBucket experiment's poor overall hit rate (52% seen one
// session, see STATUS.md "bucket-1 candidate formula" entry) is concentrated
// in landmarks=07 specifically (expected, since landmarks=05 has its own
// long, separately-confirmed clean track record) or spread more broadly.
static int gsFastMatchCount05 = 0, gsFastMismatchCount05 = 0;
static int gsFastMatchCount07 = 0, gsFastMismatchCount07 = 0;
// A second, independent candidate formula for the landmarks=07/bucket-1
// case, derived 2026-10-16 from a real register capture of the shared
// prologue (0x3000744-0x3000754, see STATUS.md) rather than numerically
// fit to match observed samples like the existing gsMediumOrHighBucket
// branch was. Never wired to anything beyond this shadow comparison.
static int gsBucket1V2MatchCount = 0, gsBucket1V2MismatchCount = 0;
static int gsBucket2V2MatchCount = 0, gsBucket2V2MismatchCount = 0;
// Shadow-validation ONLY, not wired to anything real yet: does our own C
// replica of the real "cache bucket" check (0x30007c8-0x30007ec, the thing
// that decides landmarks=05 vs 07) correctly predict which path the real
// hardware actually took, computed WITHOUT running the expensive per-sample
// loop? This gates whether the eventual real HLE jump is even safe to
// attempt -- needs to be proven reliable here first, the same way
// gsFastPredict itself was, before it's ever used to decide anything real.
static int gsEligibilityMatchCount = 0;
static int gsEligibilityMismatchCount = 0;
// Shadow-validation of the FULL jump (see gsJumpValidationPrepare/Check,
// defined near gsTryRealJump below), still with gsHleJumpEnabled OFF: did
// the 3 channel struct fields gsTryRealJump *would* have written match
// what the real interpreter actually wrote for this same call, checked at
// the real routine's own 0x3000AD4 (right after it finishes writing all
// 3 fields, right before the Thumb switch)? This is the last gate before
// gsHleJumpEnabled can be trusted.
static bool gsJumpValidationPending = false;
static uint32_t gsJumpValidationChan = 0;
static uint32_t gsJumpValidationPredictedFw = 0;
static uint32_t gsJumpValidationPredictedCount = 0;
static uint32_t gsJumpValidationPredictedPtr = 0;
static uint32_t gsJumpValidationNumFetches = 0;
static int gsJumpValidationMatchCount = 0;
static int gsJumpValidationMismatchCount = 0;
// Same idea, but for the Block1 (type&0x40, ipByte==0) synth routine's own
// write-back formulas (gsSynthBlock1Predict's outFinalPhase/Count/Ptr) --
// completely separate from the landmarks=05 path above (different routine,
// different channels). Needed because gsSynthBlock1Predict's accumulator
// math was validated against real audio, but its 3 struct-field write-back
// formulas (derived from reading the disassembly's epilogue, not from a
// hardware probe) never have been. Must reach the same 100%-clean standard
// as gsJumpValidationMatchCount/MismatchCount before Block1 can be wired
// into gsTryRealJump for real.
static bool gsJumpValidationPendingB1 = false;
static uint32_t gsJumpValidationChanB1 = 0;
static uint32_t gsJumpValidationPredictedFwB1 = 0;
static uint32_t gsJumpValidationPredictedCountB1 = 0;
static uint32_t gsJumpValidationPredictedPtrB1 = 0;
static uint32_t gsJumpValidationStatusAtPrepareB1 = 0;
static uint32_t gsJumpValidationRawCountB1 = 0;
static uint32_t gsJumpValidationByteCP3B1 = 0;
static uint32_t gsJumpValidationFreqB1 = 0;
static uint32_t gsJumpValidationEntryPtrB1 = 0;
static int gsJumpValidationMatchCountB1 = 0;
static int gsJumpValidationMismatchCountB1 = 0;
// Same idea, for gsSynthBucket1PredictV2's write-back formulas (fw/count/
// currentPointer) -- see gsJumpValidationPrepareBucket1/CheckBucket1 below.
// Must show a long, clean track record here (same bar as everything else in
// this file) before bucket 1's real jump could ever be wired in -- this is
// exactly the step that was skipped for Block1 the first time, which wrote
// corrupt channel state for real before the gap was caught (see STATUS.md).
static bool gsJumpValidationPendingBucket1 = false;
static uint32_t gsJumpValidationChanBucket1 = 0;
static uint32_t gsJumpValidationPredictedFwBucket1 = 0;
static uint32_t gsJumpValidationPredictedCountBucket1 = 0;
static uint32_t gsJumpValidationPredictedPtrBucket1 = 0;
static uint32_t gsJumpValidationEntryCountBucket1 = 0;
static uint32_t gsJumpValidationNumFetchesBucket1 = 0;
static int gsJumpValidationMatchCountBucket1 = 0;
static int gsJumpValidationMismatchCountBucket1 = 0;
static bool gsJumpValidationPendingBucket2 = false;
static uint32_t gsJumpValidationChanBucket2 = 0;
static uint32_t gsJumpValidationPredictedFwBucket2 = 0;
static uint32_t gsJumpValidationPredictedCountBucket2 = 0;
static uint32_t gsJumpValidationPredictedPtrBucket2 = 0;
static uint32_t gsJumpValidationEntryCountBucket2 = 0;
static uint32_t gsJumpValidationNumFetchesBucket2 = 0;
static int gsJumpValidationMatchCountBucket2 = 0;
static int gsJumpValidationMismatchCountBucket2 = 0;
static bool gsJumpValidationPendingBucket0 = false;
static uint32_t gsJumpValidationChanBucket0 = 0;
static uint32_t gsJumpValidationPredictedFwBucket0 = 0;
static uint32_t gsJumpValidationPredictedCountBucket0 = 0;
static uint32_t gsJumpValidationPredictedPtrBucket0 = 0;
static int gsJumpValidationMatchCountBucket0 = 0;
static int gsJumpValidationMismatchCountBucket0 = 0;
static bool gsJumpValidationPendingEarlyExit = false;
static uint32_t gsJumpValidationChanEarlyExit = 0;
static uint32_t gsJumpValidationEntryCountEarlyExit = 0;
static uint32_t gsJumpValidationEntryPtrEarlyExit = 0;
static uint32_t gsJumpValidationPredictedFwEarlyExit = 0;
static uint32_t gsJumpValidationNumFetchesEarlyExit = 0;
static uint32_t gsJumpValidationR0vEarlyExit = 0;
// Same idea, for gsSynthTypeFixPredict (TONEDATA_TYPE_FIX, type&0x08).
// Validates BOTH the write-back (count/ptr; fw predicted unchanged) AND the
// accumulator contents directly (full 352-sample array compare against real
// before/after snapshots), since this path has no gsShadowRun-compatible
// ground truth (its own exit point, 0x3000AC8, isn't GS_EXIT_PC).
static bool gsJumpValidationPendingTypeFix = false;
static uint32_t gsJumpValidationChanTypeFix = 0;
static uint32_t gsJumpValidationMixBaseTypeFix = 0;
static uint32_t gsJumpValidationPredictedFwTypeFix = 0;
static uint32_t gsJumpValidationPredictedCountTypeFix = 0;
static uint32_t gsJumpValidationPredictedPtrTypeFix = 0;
static int32_t gsJumpValidationPredictedAccTypeFix[GS_SHADOW_SAMPLES];
static int32_t gsJumpValidationBeforeAccTypeFix[GS_SHADOW_SAMPLES];
static int gsJumpValidationMatchCountTypeFix = 0;
static int gsJumpValidationMismatchCountTypeFix = 0;
static int gsJumpValidationAccMatchCountTypeFix = 0;
static int gsJumpValidationAccMismatchCountTypeFix = 0;
// Separate bucket: mismatches where the channel's status byte changed between
// prepare and check (almost certainly a new note retriggered that channel
// mid-frame, overwriting its envelope state for reasons unrelated to Block1's
// own write-back math) -- counted apart from genuine formula mismatches so
// the two don't get confused while deriving the write-back formulas.
static int gsJumpValidationStatusChangedB1 = 0;
// Bumped from 400 for the type&0x40 Azahar investigation: in a busy
// overworld scene the buffer was filling up completely (confirmed: exactly
// 400 entries logged) with OTHER diagnostic output (armside chanread/call N
// run, flagProbe/mulProbe, etc) before any type40[...] channel diagnostic
// ever got a turn -- the buffer never resets mid-session, so once full it
// silently drops everything for the rest of the run. 4000 entries * 160
// bytes/entry = 640KB max, trivial for SD storage.
#define GS_SHADOW_LOG_MAX 4000
static char gsShadowLog[GS_SHADOW_LOG_MAX][160];
static int gsShadowLogCount = 0;
#endif // GS_DIAGNOSTICS

// Forward declaration: the periodic frame-count-based dump trigger in
// gui-runner.c (every ~600 drawn frames) wasn't firing during the type&0x40
// investigation's Azahar test (confirmed: NO diagnostic file -- not just
// this log, also pc_histogram.log/mix_snapshots.bin etc that share that same
// periodic call site -- updated after 5+ real minutes of active overworld
// play at a healthy ~32fps, which should have crossed that threshold many
// times over). Root cause not yet found. Decouple from it entirely with a
// call-count-based trigger here instead, so we always get SOME data without
// depending on whatever's wrong with the frame-based path.
void gsShadowDump(void);

#ifdef GS_DIAGNOSTICS
static void gsShadowLogf(const char* fmt, ...) {
	if (!gsShadowDiagnosticsEnabled || gsShadowLogCount >= GS_SHADOW_LOG_MAX) {
		return;
	}
	va_list args;
	va_start(args, fmt);
	vsnprintf(gsShadowLog[gsShadowLogCount], sizeof(gsShadowLog[0]), fmt, args);
	va_end(args);
	++gsShadowLogCount;
	if (gsShadowLogCount == 30 || gsShadowLogCount == 100 || gsShadowLogCount == 250 ||
		gsShadowLogCount == 1000 || gsShadowLogCount == 2000 || gsShadowLogCount == GS_SHADOW_LOG_MAX) {
		gsShadowDump();
	}
}

// ---- fake memory backend: IWRAM is a local scratch copy (read/write),
// ROM/EWRAM are read-only passthroughs to the real cartridge/work RAM,
// everything else is a harmless no-op (e.g. the DMA-control-register poke
// in the routine's rare stack-growth-check path -- doesn't affect any of
// the audio-relevant registers, confirmed from the disassembly). ----
static uint8_t gsScratchIwram[0x8000];
static struct GBA* gsShadowRealGba;
static bool gsShadowOutOfBounds;

static bool gsResolve(uint32_t address, uint8_t** outPtr, bool forWrite) {
	if (address < 0x03008000 && address >= 0x03000000) {
		*outPtr = &gsScratchIwram[address & 0x7FFF];
		return true;
	}
	if (forWrite) {
		return false; // no-op write to anything outside our scratch IWRAM
	}
	if (gsShadowRealGba->memory.rom && address >= 0x08000000 && address < 0x08000000 + gsShadowRealGba->memory.romSize) {
		*outPtr = (uint8_t*) gsShadowRealGba->memory.rom + (address - 0x08000000);
		return true;
	}
	if (gsShadowRealGba->memory.wram && address >= 0x02000000 && address < 0x02040000) {
		*outPtr = (uint8_t*) gsShadowRealGba->memory.wram + (address - 0x02000000);
		return true;
	}
	return false; // read from an unmodeled region -- treated as 0
}

// Early-exit "find L" investigation (2026-10-17, see STATUS.md): instead of
// guessing ROM header layout blindly, trace every real load instruction
// gsShadowRun's re-simulation issues while this flag is armed, so the
// address L gets read from shows up directly. Armed only for the first 2
// early-exit calls (gsCaptureEarlyExitDirect sets gsLTraceArmed before
// calling gsShadowRun), logged to its own file to avoid flooding anything
// else.
bool gsLTraceArmed = false;
static int gsLTraceLogCount = 0;
static void gsLTraceLog(const char* kind, uint32_t address, uint32_t value) {
	if (!gsLTraceArmed || gsLTraceLogCount >= 400) {
		return;
	}
	++gsLTraceLogCount;
	FILE* f = fopen("sdmc:/3ds/mgba/ltrace.log", "a");
	if (f) {
		fprintf(f, "%s addr=%X val=%X\n", kind, address, value);
		fclose(f);
	}
}

// Cheap, always-on (diagnostics build) companion tracer: 2026-10-17 ltrace.log
// captures showed the loop-restart pointer+length pair gets read fresh from a
// FIXED IWRAM table slot (0x3007E3C/0x3007E40 for chan=0x20031A0) on every
// wrap, NOT from the EWRAM channel struct. Need a second channel's slot
// address to solve for the chan->table mapping, so this fires for EVERY
// early-exit "partial" call (not just the first 2), tagged with chan, scoped
// to just that narrow IWRAM range to stay cheap.
bool gsLTraceTableArmed = false;
uint32_t gsLTraceTableChan = 0;
static int gsLTraceTableLogCount = 0;
static void gsLTraceTableLog(const char* kind, uint32_t address, uint32_t value) {
	if (!gsLTraceTableArmed || gsLTraceTableLogCount >= 2000) {
		return;
	}
	if (address < 0x3007D00 || address >= 0x3007F00) {
		return;
	}
	++gsLTraceTableLogCount;
	FILE* f = fopen("sdmc:/3ds/mgba/looptable.log", "a");
	if (f) {
		fprintf(f, "chan=%X %s addr=%X val=%X\n", gsLTraceTableChan, kind, address, value);
		fclose(f);
	}
}

// Ring buffer of the last 24 real load/store accesses (any address) made
// during a shadow replay, so when we see an access specifically hit the
// known "L lands here" scratch slot (0x3007E40, 0x3007DFC-ish family), we
// can dump what led up to it -- in particular the actual SOURCE address the
// value was read from a couple instructions earlier, which is the thing
// we're actually hunting (not the scratch relay slot itself).
#define GS_RING_SIZE 24
struct GsRingEntry { char kind[4]; uint32_t addr; uint32_t val; uint32_t pc; };
static struct GsRingEntry gsRing[GS_RING_SIZE];
static int gsRingPos = 0;
bool gsLoopSourceDumped = false;
static void gsRingPush(struct ARMCore* cpu, const char* kind, uint32_t address, uint32_t value) {
	if (!gsLTraceTableArmed) {
		return;
	}
	struct GsRingEntry* slot = &gsRing[gsRingPos % GS_RING_SIZE];
	slot->kind[0] = kind[0]; slot->kind[1] = kind[1]; slot->kind[2] = kind[2]; slot->kind[3] = 0;
	slot->addr = address;
	slot->val = value;
	slot->pc = cpu ? cpu->gprs[15] : 0;
	++gsRingPos;
	bool isLenSlot = (address == 0x3007E40) || (address == 0x3007E00) || (address == 0x3007E30);
	if (isLenSlot && !gsLoopSourceDumped && gsRingPos >= 4) {
		gsLoopSourceDumped = true;
		FILE* f = fopen("sdmc:/3ds/mgba/loopsource.log", "a");
		if (f) {
			fprintf(f, "=== chan=%X triggerAddr=%X triggerVal=%X ===\n", gsLTraceTableChan, address, value);
			int n = gsRingPos < GS_RING_SIZE ? gsRingPos : GS_RING_SIZE;
			for (int i = 0; i < n; ++i) {
				int idx = (gsRingPos - n + i) % GS_RING_SIZE;
				fprintf(f, "  [%d] pc=%X %s addr=%X val=%X\n", i, gsRing[idx].pc, gsRing[idx].kind, gsRing[idx].addr,
					gsRing[idx].val);
			}
			if (cpu) {
				fprintf(f, "  regs:");
				for (int r = 0; r < 16; ++r) {
					fprintf(f, " r%d=%X", r, cpu->gprs[r]);
				}
				fprintf(f, "\n");
			}
			// Raw IWRAM code bytes around the landmark PC, for manual ARM
			// disassembly -- we need to see the actual instructions deciding
			// which table slot to use, not just infer it from data values.
			uint8_t* codep;
			uint32_t codeBase = 0x3000970;
			if (gsResolve(codeBase, &codep, false)) {
				fprintf(f, "  code@%X:", codeBase);
				for (int w = 0; w < 16; ++w) {
					uint32_t word;
					memcpy(&word, codep + w * 4, 4);
					fprintf(f, " %08X", word);
				}
				fprintf(f, "\n");
			}
			fclose(f);
		}
	}
}

static uint32_t gsLoad32(struct ARMCore* cpu, uint32_t address, int* cycleCounter) {
	(void) cycleCounter;
	uint8_t* p;
	if (!gsResolve(address & ~3u, &p, false)) {
		return 0;
	}
	uint32_t v;
	memcpy(&v, p, 4);
	gsLTraceLog("L32", address, v);
	gsLTraceTableLog("L32", address, v);
	gsRingPush(cpu, "L32", address, v);
	return v;
}

static uint32_t gsLoad16(struct ARMCore* cpu, uint32_t address, int* cycleCounter) {
	(void) cycleCounter;
	uint8_t* p;
	if (!gsResolve(address & ~1u, &p, false)) {
		return 0;
	}
	uint16_t v;
	memcpy(&v, p, 2);
	gsLTraceLog("L16", address, v);
	gsLTraceTableLog("L16", address, v);
	gsRingPush(cpu, "L16", address, v);
	return v;
}

static uint32_t gsLoad8(struct ARMCore* cpu, uint32_t address, int* cycleCounter) {
	(void) cycleCounter;
	uint8_t* p;
	if (!gsResolve(address, &p, false)) {
		return 0;
	}
	gsLTraceLog("L8", address, *p);
	gsLTraceTableLog("L8", address, *p);
	gsRingPush(cpu, "L8", address, *p);
	return *p;
}

static void gsStore32(struct ARMCore* cpu, uint32_t address, int32_t value, int* cycleCounter) {
	(void) cycleCounter;
	uint8_t* p;
	gsLTraceTableLog("S32", address, (uint32_t) value);
	gsRingPush(cpu, "S32", address, (uint32_t) value);
	if (!gsResolve(address & ~3u, &p, true)) {
		return;
	}
	memcpy(p, &value, 4);
}

static void gsStore16(struct ARMCore* cpu, uint32_t address, int16_t value, int* cycleCounter) {
	(void) cycleCounter;
	uint8_t* p;
	gsLTraceTableLog("S16", address, (uint32_t) (uint16_t) value);
	gsRingPush(cpu, "S16", address, (uint32_t) (uint16_t) value);
	if (!gsResolve(address & ~1u, &p, true)) {
		return;
	}
	memcpy(p, &value, 2);
}

static void gsStore8(struct ARMCore* cpu, uint32_t address, int8_t value, int* cycleCounter) {
	(void) cycleCounter;
	uint8_t* p;
	gsLTraceTableLog("S8", address, (uint32_t) (uint8_t) value);
	gsRingPush(cpu, "S8", address, (uint32_t) (uint8_t) value);
	if (!gsResolve(address, &p, true)) {
		return;
	}
	*p = (uint8_t) value;
}

// Mirrors GBALoadMultiple/GBAStoreMultiple's address bookkeeping (see
// src/gba/memory.c) exactly, just routed through our own byte-level
// load32/store32 instead of GBA's region-dispatching ones.
static uint32_t gsLoadMultiple(struct ARMCore* cpu, uint32_t address, int mask, enum LSMDirection direction, int* cycleCounter) {
	int offset = 4;
	int popcount = 0;
	int i;
	for (i = 0; i < 16; ++i) {
		if (mask & (1 << i)) {
			++popcount;
		}
	}
	if (direction & LSM_D) {
		offset = -4;
		address -= (popcount << 2) - 4;
	}
	if (direction & LSM_B) {
		address += offset;
	}
	uint32_t addressMisalign = address & 0x3;
	address &= 0xFFFFFFFCu;
	for (i = 0; i < 16; ++i) {
		if (mask & (1 << i)) {
			cpu->gprs[i] = (int32_t) gsLoad32(cpu, address, cycleCounter);
			address += 4;
		}
	}
	if (direction & LSM_B) {
		address -= offset;
	}
	if (direction & LSM_D) {
		address -= (popcount << 2) + 4;
	}
	return address | addressMisalign;
}

static uint32_t gsStoreMultiple(struct ARMCore* cpu, uint32_t address, int mask, enum LSMDirection direction, int* cycleCounter) {
	int offset = 4;
	int popcount = 0;
	int i;
	for (i = 0; i < 16; ++i) {
		if (mask & (1 << i)) {
			++popcount;
		}
	}
	if (direction & LSM_D) {
		offset = -4;
		address -= (popcount << 2) - 4;
	}
	if (direction & LSM_B) {
		address += offset;
	}
	uint32_t addressMisalign = address & 0x3;
	address &= 0xFFFFFFFCu;
	for (i = 0; i < 16; ++i) {
		if (mask & (1 << i)) {
			gsStore32(cpu, address, cpu->gprs[i], cycleCounter);
			address += 4;
		}
	}
	if (direction & LSM_B) {
		address -= offset;
	}
	if (direction & LSM_D) {
		address -= (popcount << 2) + 4;
	}
	return address | addressMisalign;
}

// Only this narrow, specifically-analyzed window is trusted. The previous
// crash was almost certainly this check being too loose (any IWRAM
// address passed) -- a branch we hadn't modeled (e.g. the TONEDATA_TYPE_FIX
// detection jumping to 0x3000c8c) would pass that check and then execute
// genuinely unknown bytes, eventually hitting something like an SWI opcode
// and calling a NULL `irqh.swi32` function pointer. Bail immediately
// instead the moment PC leaves the address range we've actually verified.
//
// type&0x40 investigation: widened GS_TRUSTED_HIGH from 0x980 to 0xdf8 to
// also cover the separate square-wave-synth subroutine at 0x3000c8c that
// type&0x40 (looping) channels branch into (confirmed via real objdump of
// full_disasm.txt: 3 mode blocks at 0xc8c/0xd10/0xd9c, all converging back
// to `b 0x300096c`, i.e. the SAME exit tail as the main routine -- nothing
// past 0xdf8 is code, the disassembler decodes garbage/UNDEFINED there).
// This ONLY affects gsShadowRun's isolated, scratch-IWRAM ARMCore (see the
// local `struct ARMCore cpu` a few lines below) -- it never touches the
// real emulation's trusted-region check, so this is still pure shadow-only
// ground-truth tracing, not a change to the real jump's behavior.
#define GS_TRUSTED_LOW 0x03000720
#define GS_TRUSTED_HIGH 0x03000df8

static void gsSetActiveRegion(struct ARMCore* cpu, uint32_t address) {
	(void) cpu;
	if (address < GS_TRUSTED_LOW || address >= GS_TRUSTED_HIGH) {
		gsShadowOutOfBounds = true;
	}
}

static int32_t gsStall(struct ARMCore* cpu, int32_t wait) {
	(void) cpu;
	return wait;
}

// Belt-and-suspenders: if the trusted-range check somehow doesn't catch a
// stray branch before something tries to raise an SWI/undefined/bkpt trap
// (none of which should ever be reachable from the modeled path), these
// no-ops mean that's a wasted step instead of a NULL function-pointer
// call.
static void gsNoopSwi16(struct ARMCore* cpu, int immediate) { (void) cpu; (void) immediate; }
static void gsNoopSwi32(struct ARMCore* cpu, int immediate) { (void) cpu; (void) immediate; }
static void gsNoopHitIllegal(struct ARMCore* cpu, uint32_t opcode) { (void) cpu; (void) opcode; gsShadowOutOfBounds = true; }
static void gsNoopBkpt16(struct ARMCore* cpu, int immediate) { (void) cpu; (void) immediate; }
static void gsNoopBkpt32(struct ARMCore* cpu, int immediate) { (void) cpu; (void) immediate; }
static void gsNoopReadCPSR(struct ARMCore* cpu) { (void) cpu; }
static void gsNoopReset(struct ARMCore* cpu) { (void) cpu; }
static void gsNoopProcessEvents(struct ARMCore* cpu) { (void) cpu; }
static void gsNoopHitStub(struct ARMCore* cpu, uint32_t opcode) { (void) cpu; (void) opcode; }

// ---- minimal single-step loop, reusing mGBA's own _armTable dispatch (the
// part we actually trust) instead of re-deriving instruction semantics. ----
static const uint16_t gsConditionLut[16] = {
	0xF0F0, 0x0F0F, 0xCCCC, 0x3333, 0xFF00, 0x00FF, 0xAAAA, 0x5555,
	0x0C0C, 0xF3F3, 0xAA55, 0x55AA, 0x0A05, 0xF5FA, 0xFFFF, 0x0000
};

static void gsMicroStep(struct ARMCore* cpu) {
	uint32_t opcode = (uint32_t) cpu->prefetch[0];
	cpu->prefetch[0] = cpu->prefetch[1];
	cpu->gprs[ARM_PC] += 4;
	uint32_t fetchAddr = (uint32_t) cpu->gprs[ARM_PC] & cpu->memory.activeMask;
	uint32_t next;
	memcpy(&next, (const uint8_t*) cpu->memory.activeRegion + fetchAddr, 4);
	cpu->prefetch[1] = next;

	unsigned condition = opcode >> 28;
	if (condition != 0xE) {
		unsigned flags = (unsigned) cpu->cpsr.flags >> 4;
		bool conditionMet = (gsConditionLut[condition] & (1 << flags)) != 0;
		if (!conditionMet) {
			return;
		}
	}
	ARMInstruction instruction = _armTable[((opcode >> 16) & 0xFF0) | ((opcode >> 4) & 0x00F)];
	instruction(cpu, opcode);
}

// Attempts to run the real mixer routine's exact bytes, starting from the
// exact register state captured at entry, using mGBA's own ARM instruction
// implementations against an isolated scratch copy of IWRAM. Returns false
// (predicts nothing) if it can't safely finish (runs too long, or control
// flow leaves the IWRAM range we copied).
static bool gsShadowRun(struct GBA* gba, const uint32_t regs[17], int32_t predictedAccum[GS_SHADOW_SAMPLES],
	uint32_t* traceOut, int* traceCountOut, int* stepsOut, uint32_t checkpointOut[6], int logIdx) {
	if (!gba->memory.iwram) {
		return false;
	}
	memcpy(gsScratchIwram, gba->memory.iwram, 0x8000);
	gsShadowRealGba = gba;
	gsShadowOutOfBounds = false;

	if (logIdx < 3 && gba->memory.wram && regs[4] >= 0x02000000 && regs[4] + 64 <= 0x02040000) {
		const uint8_t* chanCheck = (const uint8_t*) gba->memory.wram + (regs[4] - 0x02000000);
		uint32_t fwCheck, freqCheck;
		memcpy(&fwCheck, chanCheck + 0x1C, 4);
		memcpy(&freqCheck, chanCheck + 0x20, 4);
		gsShadowLogf("call %d armside chanread: r4=%X fw=%08X freq=%08X", logIdx, regs[4], fwCheck, freqCheck);
	}

	struct ARMCore cpu;
	memset(&cpu, 0, sizeof(cpu));
	int i;
	for (i = 0; i < 16; ++i) {
		cpu.gprs[i] = (int32_t) regs[i];
	}
	cpu.cpsr.packed = (int32_t) regs[16];
	cpu.executionMode = MODE_ARM;
	cpu.privilegeMode = MODE_SYSTEM;

	cpu.memory.load32 = gsLoad32;
	cpu.memory.load16 = gsLoad16;
	cpu.memory.load8 = gsLoad8;
	cpu.memory.store32 = gsStore32;
	cpu.memory.store16 = gsStore16;
	cpu.memory.store8 = gsStore8;
	cpu.memory.loadMultiple = gsLoadMultiple;
	cpu.memory.storeMultiple = gsStoreMultiple;
	cpu.memory.setActiveRegion = gsSetActiveRegion;
	cpu.memory.stall = gsStall;
	cpu.memory.activeRegion = (const uint32_t*) gsScratchIwram;
	cpu.memory.activeMask = 0x7FFF;
	cpu.memory.activeSeqCycles32 = 0;
	cpu.memory.activeNonseqCycles32 = 0;
	cpu.memory.activeSeqCycles16 = 0;
	cpu.memory.activeNonseqCycles16 = 0;

	cpu.irqh.reset = gsNoopReset;
	cpu.irqh.processEvents = gsNoopProcessEvents;
	cpu.irqh.swi16 = gsNoopSwi16;
	cpu.irqh.swi32 = gsNoopSwi32;
	cpu.irqh.hitIllegal = gsNoopHitIllegal;
	cpu.irqh.bkpt16 = gsNoopBkpt16;
	cpu.irqh.bkpt32 = gsNoopBkpt32;
	cpu.irqh.readCPSR = gsNoopReadCPSR;
	cpu.irqh.hitStub = gsNoopHitStub;

	// Reconstruct the prefetch pipeline to match what real mGBA would have
	// had at the instant this register snapshot was captured: gprs[PC], as
	// observed by our own watch hooks, always reads 4 ahead of the
	// instruction that's actually about to execute (confirmed by tracing
	// ARMWritePC/ARMReset's own pipeline fill -- the same relationship
	// holds for every one of our watch addresses, not just this one).
	uint32_t entryPc = (uint32_t) cpu.gprs[ARM_PC]; // == GS_ENTRY_PC, captured value
	memcpy(&cpu.prefetch[0], &gsScratchIwram[(entryPc - 4) & 0x7FFF], 4);
	memcpy(&cpu.prefetch[1], &gsScratchIwram[entryPc & 0x7FFF], 4);

	static uint32_t gsLastTrace[16];
	static int gsLastTraceCount;
	gsLastTraceCount = 0;

	// Landmark addresses that distinguish which real code path a call took
	// (the simple one-batch path vs. the early-exit/wraparound/loop-restart
	// handling), so we can tell whether a mismatching call is running code
	// we haven't actually verified yet, instead of guessing from one
	// hardcoded checkpoint. Bit i set == PC reached gsLandmarks[i] at least
	// once during this call's replay.
	static const uint32_t gsLandmarks[8] = {
		0x0300077C, // continuing past the batch precompute (common case)
		0x0300081C, // start of the main per-sample loop setup
		0x03000820, // main loop entry (full batch path)
		0x0300091C, // early-exit-from-batch / alternate loop entry
		0x03000944, // loop-restart / sample-exhausted check
		0x0300097C, // loop-point restart handling
		0x03000994, // alternate exit after loop-restart
		0x030009B8, // bare 2-register-pop exit
	};
	uint32_t landmarksHit = 0;

	// Bucket-1 precise probes (see STATUS.md "BREAKTHROUGH" entry): the
	// disassembled bucket-1 template (0x3000824-0x3000844) uses conditional
	// execution (ldrsbpl, mlane) whose real predicate outcomes can't be
	// trusted from reading the disassembly alone -- same lesson this file
	// already learned the hard way for the main loop (3 real bugs from
	// hand-translation before switching to real-register-driven probes).
	// Gated on this call's own bucket (computed the same way
	// gsComputeEligibility does, straight from regs[] -- cheap, no extra
	// interpretation needed) so these checks are free no-ops for the other
	// two buckets. Bounded to the first GS_BUCKET1_PROBE_MAX occurrences,
	// shadow-only, dumped via gsShadowLogf (never affects the real jump).
	bool gsIsBucket1 = false;
	{
		uint32_t pr4chan = regs[4];
		if (gba->memory.wram && pr4chan >= 0x02000000 && pr4chan + 64 <= 0x02040000) {
			const uint8_t* pchan = (const uint8_t*) gba->memory.wram + (pr4chan - 0x02000000);
			uint32_t pfreq;
			memcpy(&pfreq, pchan + 0x20, 4);
			uint32_t pstep = regs[12] * pfreq;
			bool ppl1 = ((int32_t) (pstep - 0x800000u)) >= 0;
			bool ppl2 = ((int32_t) (pstep - 0x1000000u)) >= 0;
			gsIsBucket1 = ppl1 && !ppl2;
		}
	}
	// TONEDATA_TYPE_FIX investigation (2026-10-17, see STATUS.md): brand new
	// territory, never captured before -- known only from a single old
	// disassembly note (0x3000a58-0x3000aa8, "reads 4 raw ROM bytes via
	// ldm r3!,{sl}, no resampling/phase math, the fixed-frequency/
	// no-interpolation fast path"). GS_TRUSTED_HIGH (0x3000DF8) already
	// covers that address range, so gsShadowRun can replay these calls as
	// real ground truth with zero changes -- just need to capture what
	// actually happens there, the same way the bucket-1 dispatch mechanism
	// was decoded. Dump a wide raw-bytes snapshot (for objdump) plus a
	// handful of register probes at round addresses spanning the known
	// range, for the first few real type&0x08 calls each session.
	bool gsIsTypeFix = false;
	{
		uint32_t pr4chanF = regs[4];
		if (gba->memory.wram && pr4chanF >= 0x02000000 && pr4chanF + 64 <= 0x02040000) {
			const uint8_t* pchanF = (const uint8_t*) gba->memory.wram + (pr4chanF - 0x02000000);
			gsIsTypeFix = (pchanF[1] & 0x08) != 0;
		}
	}
#define GS_TYPEFIX_CAPTURE_MAX 6
	static int gsTypeFixCaptureCount = 0;
	if (gsIsTypeFix && gsTypeFixCaptureCount < GS_TYPEFIX_CAPTURE_MAX) {
		int tfIdx = gsTypeFixCaptureCount++;
		char tfName[64];
		snprintf(tfName, sizeof(tfName), "sdmc:/3ds/mgba/typefix_dump_%d.bin", tfIdx);
		FILE* tf = fopen(tfName, "wb");
		if (tf) {
			// 0x3000A20-0x3000AE0 (192 bytes): the known entry area with
			// generous margin on both sides, same width-with-margin approach
			// already used for the bucket-1 dispatch dump.
			fwrite(&gsScratchIwram[0xA20], 1, 0xC0, tf);
			fclose(tf);
		}
		uint32_t fwTf, freqTf;
		memcpy(&fwTf, (const uint8_t*) gba->memory.wram + (regs[4] - 0x02000000) + 0x1C, 4);
		memcpy(&freqTf, (const uint8_t*) gba->memory.wram + (regs[4] - 0x02000000) + 0x20, 4);
		gsShadowLogf("call %d TYPEFIX capture#%d chan=%X fw=%X freq=%X r2count=%X r3ptr=%X r12=%X", logIdx, tfIdx,
			regs[4], fwTf, freqTf, regs[2], regs[3], regs[12]);
	}
	// Precise register probe: real r11(fp) and r3/sl/r6 captured DIRECTLY
	// from the CPU right before the first real `mla` executes (0x3000a64,
	// so pc==0x3000a68 per the established +4 rule) -- to settle the fp*2
	// question with a direct read instead of inferring it indirectly from
	// accumulator deltas (which left an unexplained 31/32 residual, see
	// STATUS.md).
#define GS_TYPEFIX_FP_PROBE_MAX 6
	static int gsTypeFixFpProbeCount = 0;
	bool gsTypeFixFpArmedThisCall = gsIsTypeFix && gsTypeFixFpProbeCount < GS_TYPEFIX_FP_PROBE_MAX;
	bool gsTypeFixFpSeen = false;
	uint32_t gsTypeFixFpReal = 0, gsTypeFixSlReal = 0, gsTypeFixR3Real = 0;

#define GS_BUCKET1_PROBE_MAX 4
	static int gsBucket1ProbeCount = 0;
	// landmarksHit isn't known to be 0x07 until the call finishes, so probe
	// speculatively for every bucket-1 call within budget and only actually
	// log the captured values at the end if this call turns out to hit
	// landmarks=07 (see the dump block after the step loop below).
	bool gsB1ArmedThisCall = gsIsBucket1 && gsBucket1ProbeCount < GS_BUCKET1_PROBE_MAX;
	// One checkpoint per address of interest in the bucket-1 template
	// (0x3000824-0x3000848, see STATUS.md). Each entry captures r3/r6/r7/r9/ip
	// plus NZCV flags right BEFORE the instruction at that address executes
	// (per this file's established "pc observed is 4 bytes ahead" rule), for
	// the first unrolled sample slot only. Array-based, same pattern as
	// gsSweepAddrs/gsSweepSnap above, to answer (from real data, not
	// disassembly-reading) exactly how the interpolated sample, the r6
	// baseline update, and the two conditional/unconditional byte fetches
	// are computed.
	// Extended from just the first unrolled group (9 addresses) to all 4
	// (36 addresses, each group +0x24 from the last) -- a single-group
	// snapshot can't distinguish "my formula is wrong" from "my formula is
	// right but I'm feeding it the wrong post-sample-0 state", since the
	// ±1 drift found afterward only shows up a few samples in. Covering
	// samples 0-3 directly against real registers settles that.
#define GS_B1_PROBE_ADDR_COUNT 36
	static const uint32_t gsB1ProbeAddrs[GS_B1_PROBE_ADDR_COUNT] = {
		0x03000828, 0x0300082C, 0x03000830, 0x03000834, 0x03000838,
		0x0300083C, 0x03000840, 0x03000844, 0x03000848,
		0x0300084C, 0x03000850, 0x03000854, 0x03000858, 0x0300085C,
		0x03000860, 0x03000864, 0x03000868, 0x0300086C,
		0x03000870, 0x03000874, 0x03000878, 0x0300087C, 0x03000880,
		0x03000884, 0x03000888, 0x0300088C, 0x03000890,
		0x03000894, 0x03000898, 0x0300089C, 0x030008A0, 0x030008A4,
		0x030008A8, 0x030008AC, 0x030008B0, 0x030008B4,
	};
	static uint32_t gsB1ProbeSnap[GS_B1_PROBE_ADDR_COUNT][6]; // r3,r6,r7,r9,ip(r12),r0
	static uint32_t gsB1ProbeFlags[GS_B1_PROBE_ADDR_COUNT]; // packed N<<3|Z<<2|C<<1|V
	bool gsB1ProbeSeen[GS_B1_PROBE_ADDR_COUNT] = {false};

	// Per-sub-sample snapshot of {r3,r6,r7,ip} right after each of the 4
	// unrolled sub-iterations' phase-advance+conditional-fetch sequence,
	// for the FIRST outer loop pass only (samples 0-3). r3=ROM ptr,
	// r6=current sample, r7=phase, r12(ip)=delta.
	static const uint32_t gsSubAddrs[4] = {0x03000838, 0x0300085C, 0x03000880, 0x030008A4};
	static uint32_t gsSubSnap[4][4];
	bool gsSubSeen[4] = {false, false, false, false};
	memset(gsSubSnap, 0, sizeof(gsSubSnap));
	// landmarks=07 investigation: sweep every address in the self-modified
	// code's destination region (0x3000820-0x300084C, the 13 words the
	// cache-recompute block -- see gsComputeEligibility's comment --
	// actually overwrites before falling into the main loop) and snapshot
	// r0/r1/r2/r6/r9/sl at each one, for the first sample group only. Hand-
	// decoding the self-modified instructions from a static IWRAM dump and
	// back-calculating expected r9 from accumulator deltas both proved
	// unreliable (see STATUS.md) -- this instead reads the REAL registers
	// directly off the real instruction-stepping replay, no inference.
#define GS_SWEEP_ADDR_COUNT 17
	static const uint32_t gsSweepAddrs[GS_SWEEP_ADDR_COUNT] = {
		0x03000820, 0x03000824, 0x03000828, 0x0300082C, 0x03000830, 0x03000834, 0x03000838, 0x0300083C,
		0x03000840, 0x03000844, 0x03000848, 0x0300084C, 0x03000850, 0x03000854, 0x03000858, 0x0300085C,
		0x03000860,
	};
	static uint32_t gsSweepSnap[GS_SWEEP_ADDR_COUNT][6]; // r0,r1,r2,r6,r9,sl(r10)
	bool gsSweepSeen[GS_SWEEP_ADDR_COUNT] = {false};
	// General version of the above: precise checkpoint right before EVERY
	// sample's own mul/mulne decision (0x3000824/848/86c/890, repeating
	// every outer-loop pass), to see exactly what phase(r7)/delta(ip)/
	// curByte(r6)/r9 real hardware has entering that EXACT sample's own
	// computation -- across as many samples as we can capture, not just
	// the first unrolled group.
	static const uint32_t gsMulAddrs[4] = {0x03000828, 0x0300084C, 0x03000870, 0x03000894};
#define GS_PRE_SAMPLE_MAX 24
	static uint32_t gsPreSample[GS_PRE_SAMPLE_MAX][4]; // r7, r12(ip), r6, r9
	int gsPreSampleCount = 0;

	// Diagnostico puntual: capturar la bandera N (que decide "pl"/"mi") justo
	// antes de que se ejecute "addpl r6,ip,r6" en 0x3000838 (grupo 0, bloque
	// 1), para confirmar de forma directa -- sin calcular a mano -- si el
	// hardware real realmente toma la rama "pl" ahi. Los datos capturados a
	// mano (r6/ip sin cambiar en preSample[1]) sugieren que NO la toma,
	// aunque mi calculo de phase+step a mano da un resultado positivo (bit31
	// en 0) que debería dar "pl"=true. Esto resuelve la contradiccion.
	bool gsFlagProbeSeen = false;
	uint32_t gsFlagProbeN = 0;
	uint32_t gsFlagProbeR6Before = 0;
	uint32_t gsFlagProbeR6After = 0;
	bool gsFlagProbeR6AfterSeen = false;
	uint32_t gsFlagProbeR7Before = 0; // r7 justo antes de "adds r7,r7,r4" (0x3000834)
	uint32_t gsFlagProbeR4 = 0; // r4 (step) real, leido directo de la CPU, no calculado por nosotros
	uint32_t gsFlagProbeR7After = 0; // r7 justo despues de esa suma (ya con el bit N que vimos)
	bool gsFlagProbeEntrySeen = false;
	bool gsBlock1ThresholdSeen = false;
	bool gsBlock1Phase1Seen = false;
	bool gsBlock1ExitSeen = false;
	// Captura directa de "ip" (r12) justo antes de "mul r4,ip,lr" (0x3000740)
	// -- para comparar contra regs[12] capturado en la entrada de la
	// funcion (nuestro "r12divfreq"), y ver si de verdad son iguales o si
	// cambia algo entremedio que no hemos rastreado.
	bool gsMulIpSeen = false;
	uint32_t gsMulIp = 0;
	uint32_t gsMulLr = 0;
	uint32_t gsMulR4After = 0;
	bool gsMulR4AfterSeen = false;

	int steps;
	for (steps = 0; steps < GS_MAX_STEPS; ++steps) {
		uint32_t pc = (uint32_t) cpu.gprs[ARM_PC];
		static int gsType40TraceCallIdx = -1;
		if (logIdx == 999 && steps < 40) {
			// type&0x40 investigation: unconditional PC trace for the first
			// 12 steps of the first few such calls only (capped, since this
			// runs multiple times per real call and would otherwise flood
			// the log), logged BEFORE any bail-out check so we see exactly
			// where this goes even if it leaves the trusted region or exits
			// immediately -- the other diagnostics (landmarks=00, no
			// type40ESCAPE hit) suggest it diverges very early, before
			// reaching landmark[0] at 0x0300077C.
			if (steps == 0) {
				++gsType40TraceCallIdx;
			}
			if (gsType40TraceCallIdx < 2) {
				gsShadowLogf("  type40trace call=%d step=%d pc=%X", gsType40TraceCallIdx, steps, pc);
			}
		}
		if (pc == GS_EXIT_PC) {
			break;
		}
		int li;
		for (li = 0; li < 8; ++li) {
			if (pc == gsLandmarks[li]) {
				landmarksHit |= (1u << li);
			}
		}
		if (pc == 0x030007A0) {
			// About to execute 0x300079C (`bcs 0x30007c8`), the stack-
			// overflow-check branch gating a block (0x7a0-0x7c4) that
			// repurposes r3 as scratch for stack bookkeeping ("bic r1,r3,#3
			// ... and r3,r3,#3 ... add r3,r3,sp") WITHOUT ever restoring
			// it, even though r3 is also this channel's live ROM sample
			// pointer. Real hardware's audio sounds correct, which isn't
			// possible if it regularly corrupted r3 into a stack address
			// mid-mix -- so real hardware must reliably take this branch
			// (carry set) here. Our own carry computation for the
			// preceding `cmp sl,sp` apparently doesn't match real hardware
			// closely enough to be trusted this close to the edge, so
			// force the outcome we have strong external evidence for
			// instead of guessing why the comparison itself differs.
			cpu.cpsr.c = 1;
		}
		// Moved from 0x3000A68 (TypeFix-specific, never reached -- gsShadowRun
		// apparently exhausts its step/trusted-range budget before getting
		// that far into the dispatch) to 0x3000760+4=0x3000764, right after
		// the SHARED prologue computes fp (guaranteed reachable for every
		// channel, TypeFix included, since it's common setup before any
		// per-path dispatch).
		if (gsTypeFixFpArmedThisCall && !gsTypeFixFpSeen && pc == 0x3000764) {
			gsTypeFixFpSeen = true;
			gsTypeFixFpReal = (uint32_t) cpu.gprs[11];
			gsTypeFixSlReal = (uint32_t) cpu.gprs[10];
			gsTypeFixR3Real = (uint32_t) cpu.gprs[3];
		}
		if (gsB1ArmedThisCall) {
			int b1i;
			for (b1i = 0; b1i < GS_B1_PROBE_ADDR_COUNT; ++b1i) {
				if (!gsB1ProbeSeen[b1i] && pc == gsB1ProbeAddrs[b1i]) {
					gsB1ProbeSeen[b1i] = true;
					gsB1ProbeSnap[b1i][0] = (uint32_t) cpu.gprs[3];
					gsB1ProbeSnap[b1i][1] = (uint32_t) cpu.gprs[6];
					gsB1ProbeSnap[b1i][2] = (uint32_t) cpu.gprs[7];
					gsB1ProbeSnap[b1i][3] = (uint32_t) cpu.gprs[9];
					gsB1ProbeSnap[b1i][4] = (uint32_t) cpu.gprs[12];
					gsB1ProbeSnap[b1i][5] = (uint32_t) cpu.gprs[0];
					gsB1ProbeFlags[b1i] = ((uint32_t) cpu.cpsr.n << 3) | ((uint32_t) cpu.cpsr.z << 2) |
						((uint32_t) cpu.cpsr.c << 1) | (uint32_t) cpu.cpsr.v;
				}
			}
		}
		for (li = 0; li < 4; ++li) {
			if (!gsSubSeen[li] && pc == gsSubAddrs[li]) {
				gsSubSeen[li] = true;
				gsSubSnap[li][0] = (uint32_t) cpu.gprs[3];
				gsSubSnap[li][1] = (uint32_t) cpu.gprs[6];
				gsSubSnap[li][2] = (uint32_t) cpu.gprs[7];
				gsSubSnap[li][3] = (uint32_t) cpu.gprs[12];
			}
		}
		for (li = 0; li < GS_SWEEP_ADDR_COUNT; ++li) {
			if (!gsSweepSeen[li] && pc == gsSweepAddrs[li]) {
				gsSweepSeen[li] = true;
				gsSweepSnap[li][0] = (uint32_t) cpu.gprs[0];
				gsSweepSnap[li][1] = (uint32_t) cpu.gprs[1];
				gsSweepSnap[li][2] = (uint32_t) cpu.gprs[2];
				gsSweepSnap[li][3] = (uint32_t) cpu.gprs[6];
				gsSweepSnap[li][4] = (uint32_t) cpu.gprs[9];
				gsSweepSnap[li][5] = (uint32_t) cpu.gprs[10];
			}
		}
		for (li = 0; li < 4; ++li) {
			if (pc == gsMulAddrs[li] && gsPreSampleCount < GS_PRE_SAMPLE_MAX) {
				gsPreSample[gsPreSampleCount][0] = (uint32_t) cpu.gprs[7];
				gsPreSample[gsPreSampleCount][1] = (uint32_t) cpu.gprs[12];
				gsPreSample[gsPreSampleCount][2] = (uint32_t) cpu.gprs[6];
				gsPreSample[gsPreSampleCount][3] = (uint32_t) cpu.gprs[9];
				++gsPreSampleCount;
			}
		}
		// IMPORTANTE: por la regla ya confirmada del proyecto, el pc
		// observado aqui va 4 bytes ADELANTADO de la instruccion que esta
		// por ejecutarse de verdad. O sea, para capturar el estado justo
		// ANTES de que se ejecute la instruccion en la direccion X, hay que
		// comparar pc == X+4 (no pc == X). El primer intento (comparando
		// directo, sin el +4) estaba leyendo las banderas de la instruccion
		// ANTERIOR (el `adds r9,...` del paso C, no el `adds r7,r7,r4` del
		// paso E), por eso daba un resultado contradictorio.
		// SHADOW-ONLY: real r6 (threshold) and r7 (phase) just before the
		// synth Block1 loop's "cmp r7,r6" (0x3000cc0) -- capturing the real
		// hardware's own computed threshold directly, to check gsSynthBlock1Predict's
		// hand-derived formula against it without guessing. Only the FIRST
		// occurrence per call matters (the threshold is computed once before
		// the loop, same value reused every iteration).
		if (logIdx == 999 && !gsBlock1ThresholdSeen && pc == 0x3000cc4) {
			gsBlock1ThresholdSeen = true;
			FILE* tf = fopen("sdmc:/3ds/mgba/block1_threshold.log", "a");
			if (tf) {
				fprintf(tf, "real r6(threshold)=%X r7(phase)=%X r2=%X r3=%X r4(step)=%X fp(r11)=%X\n",
					(uint32_t) cpu.gprs[6], (uint32_t) cpu.gprs[7], (uint32_t) cpu.gprs[2], (uint32_t) cpu.gprs[3],
					(uint32_t) cpu.gprs[4], (uint32_t) cpu.gprs[11]);
				fclose(tf);
			}
		}
		// SHADOW-ONLY: real r7 at the SECOND comparison (sample index 1, same
		// group) -- gives the exact real-hardware delta-per-sample
		// (phase[1]-phase[0]) directly, no formula needed.
		if (logIdx == 999 && !gsBlock1Phase1Seen && pc == 0x3000cd4) {
			gsBlock1Phase1Seen = true;
			FILE* tf = fopen("sdmc:/3ds/mgba/block1_threshold.log", "a");
			if (tf) {
				fprintf(tf, "  real r7 at sample1=%X\n", (uint32_t) cpu.gprs[7]);
				fclose(tf);
			}
		}
		// SHADOW-ONLY: real r2/r3/r7 right at the Block1 loop's own exit
		// (0x3000d0c's "b 0x300096c", captured via the +4 rule -- state just
		// before THAT instruction executes), to find out directly whether
		// real r2 still equals the precomputed r2a (gsSynthBlock1Predict's
		// write-back guess) or has already been changed by something inside
		// the loop we haven't accounted for -- needed because the real
		// written-back count field decrements by an amount that empirically
		// varies with frequency (352 for one channel, 444 for another, etc),
		// which the current "count field = r2a, untouched in the loop" model
		// cannot explain.
		if (logIdx == 999 && !gsBlock1ExitSeen && pc == 0x3000d10) {
			gsBlock1ExitSeen = true;
			FILE* tf = fopen("sdmc:/3ds/mgba/block1_threshold.log", "a");
			if (tf) {
				fprintf(tf, "  real at Block1 loop exit: r2=%X r3=%X r7=%X r8=%X\n", (uint32_t) cpu.gprs[2],
					(uint32_t) cpu.gprs[3], (uint32_t) cpu.gprs[7], (uint32_t) cpu.gprs[8]);
				fclose(tf);
			}
		}
		if (!gsFlagProbeEntrySeen && pc == 0x03000838) {
			// A punto de ejecutar "adds r7,r7,r4" (0x3000834) -- leemos r7 y
			// r4 REALES de la CPU en ese instante exacto, sin asumir nada de
			// nuestro propio calculo de "step".
			gsFlagProbeEntrySeen = true;
			gsFlagProbeR7Before = (uint32_t) cpu.gprs[7];
			gsFlagProbeR4 = (uint32_t) cpu.gprs[4];
		}
		if (!gsFlagProbeSeen && pc == 0x0300083C) {
			// A punto de ejecutar "addpl r6,ip,r6" (0x3000838) -- en este
			// punto YA se ejecuto "adds r7,r7,r4" (0x3000834), asi que la
			// bandera N refleja exactamente esa suma (la que decide "pl").
			gsFlagProbeSeen = true;
			gsFlagProbeN = cpu.cpsr.n;
			gsFlagProbeR6Before = (uint32_t) cpu.gprs[6];
			gsFlagProbeR7After = (uint32_t) cpu.gprs[7];
		}
		if (!gsMulIpSeen && pc == 0x03000744) {
			// A punto de ejecutar "mul r4,ip,lr" (0x3000740) -- ip y lr
			// REALES, tal como estan en la CPU en ese instante.
			gsMulIpSeen = true;
			gsMulIp = (uint32_t) cpu.gprs[12];
			gsMulLr = (uint32_t) cpu.gprs[14];
		}
		if (gsMulIpSeen && !gsMulR4AfterSeen && pc == 0x03000748) {
			// A punto de ejecutar "ldrsb ip,[r3]" (0x3000748) -- en este
			// punto YA se ejecuto el mul, asi que r4 ya tiene el resultado.
			gsMulR4AfterSeen = true;
			gsMulR4After = (uint32_t) cpu.gprs[4];
		}
		if (gsFlagProbeSeen && !gsFlagProbeR6AfterSeen && pc == 0x03000840) {
			// A punto de ejecutar "ldrsbpl ip,[r3,#1]!" (0x300083C) -- en
			// este punto YA se ejecuto "addpl r6,ip,r6" (0x3000838), si es
			// que se ejecuto; si no cambio, confirma que no se tomo "pl".
			gsFlagProbeR6AfterSeen = true;
			gsFlagProbeR6After = (uint32_t) cpu.gprs[6];
		}
		// Defensive, in addition to gsSetActiveRegion: sequential execution
		// (no branch) should never leave the trusted window on its own,
		// but check anyway rather than assume.
		if (pc < GS_TRUSTED_LOW || pc >= GS_TRUSTED_HIGH + 4) {
			// type&0x40 investigation: if these channels take a genuinely
			// different code path (branching somewhere outside
			// 0x3000728-0x3000970 entirely), THIS is where we'd see it --
			// log the exact PC it escaped to, for the channel's own type.
			if (gba->memory.wram && regs[4] >= 0x02000000 && regs[4] + 64 <= 0x02040000) {
				const uint8_t* chanEsc = (const uint8_t*) gba->memory.wram + (regs[4] - 0x02000000);
				if (chanEsc[1] & 0x40) {
					static int gsType40EscapeLogCount = 0;
					if (gsType40EscapeLogCount < 20) {
						++gsType40EscapeLogCount;
						gsShadowLogf("type40ESCAPE #%d addr=%X steps=%d escapedPc=%X", gsType40EscapeLogCount,
							regs[4], steps, pc);
					}
				}
			}
			if (traceOut) {
				memcpy(traceOut, gsLastTrace, sizeof(gsLastTrace));
				*traceCountOut = gsLastTraceCount;
			}
			if (checkpointOut) {
				checkpointOut[0] = landmarksHit;
			}
			return false;
		}
		if (gsLastTraceCount < 16) {
			gsLastTrace[gsLastTraceCount++] = pc;
		}
		gsMicroStep(&cpu);
		if (gsShadowOutOfBounds) {
			// type&0x40 investigation: this fires with NEITHER the PC-range
			// check above NOR a type40ESCAPE hit, meaning gsSetActiveRegion
			// itself flagged some address during this single step that
			// wasn't simply "current pc left [LOW,HIGH)" -- log exactly what
			// pc we were AT (about to execute) when this triggered, so we
			// can tell whether it's an instruction-fetch region change (e.g.
			// a taken branch we didn't expect) or something else.
			if (logIdx == 999 && gsType40TraceCallIdx < 2) {
				gsShadowLogf("  type40trace call=%d BAILED via setActiveRegion at step=%d pc_was=%X newpc=%X",
					gsType40TraceCallIdx, steps, pc, (uint32_t) cpu.gprs[ARM_PC]);
			}
			if (traceOut) {
				memcpy(traceOut, gsLastTrace, sizeof(gsLastTrace));
				*traceCountOut = gsLastTraceCount;
			}
			if (checkpointOut) {
				checkpointOut[0] = landmarksHit;
			}
			return false;
		}
	}
	if (steps >= GS_MAX_STEPS) {
		if (checkpointOut) {
			checkpointOut[0] = landmarksHit;
		}
		return false; // didn't reach the exit in a sane number of steps -- bail, don't guess
	}

	if (traceOut) {
		memcpy(traceOut, gsLastTrace, sizeof(gsLastTrace));
		*traceCountOut = gsLastTraceCount;
	}
	*stepsOut = steps;
	if (checkpointOut) {
		checkpointOut[0] = landmarksHit;
	}
	if (logIdx < 8) {
		gsShadowLogf("call %d mulProbe: ip=%X lr=%X r4after=%X landmarks=%02X", logIdx, gsMulIp, gsMulLr,
			gsMulR4After, landmarksHit);
		gsShadowLogf("call %d flagProbe2: r7before=%X r4real=%X r7after=%X", logIdx, gsFlagProbeR7Before,
			gsFlagProbeR4, gsFlagProbeR7After);
	}
	// type&0x40 investigation: does the REAL ground-truth replay (gsShadowRun,
	// which doesn't exclude by type at all) even successfully trace these
	// looping channels through to the normal exit? If it bails (ok=false) or
	// hits unexpected landmarks, that's direct evidence they take some
	// different code path entirely, not just "same path, different
	// count/ptr semantics".
	if (gba->memory.wram && regs[4] >= 0x02000000 && regs[4] + 64 <= 0x02040000) {
		const uint8_t* chanT = (const uint8_t*) gba->memory.wram + (regs[4] - 0x02000000);
		static int gsType40RunLogCount = 0;
		if ((chanT[1] & 0x40) && gsType40RunLogCount < 40) {
			++gsType40RunLogCount;
			gsShadowLogf("type40RUN #%d addr=%X ok=%d steps=%d landmarks=%02X", gsType40RunLogCount, regs[4],
				steps < GS_MAX_STEPS, steps, landmarksHit);
		}
	}
	if (logIdx < 1) {
		int li;
		for (li = 0; li < 4; ++li) {
			gsShadowLogf("call %d sub%d: seen=%d r3=%X r6=%X r7=%X ip=%X", logIdx, li, gsSubSeen[li],
				gsSubSnap[li][0], gsSubSnap[li][1], gsSubSnap[li][2], gsSubSnap[li][3]);
		}
		gsShadowLogf("call %d flagProbe: seen=%d N=%u r6before=%X r6afterSeen=%d r6after=%X", logIdx,
			gsFlagProbeSeen, gsFlagProbeN, gsFlagProbeR6Before, gsFlagProbeR6AfterSeen, gsFlagProbeR6After);
		int ps;
		for (ps = 0; ps < gsPreSampleCount; ++ps) {
			int32_t realPhase = (int32_t) gsPreSample[ps][0];
			int32_t realDelta = (int32_t) gsPreSample[ps][1];
			int32_t realCurByte = (int32_t) gsPreSample[ps][2];
			int32_t r9FromRealInputs = (int32_t) ((uint32_t) realPhase * (uint32_t) realDelta);
			r9FromRealInputs = r9FromRealInputs >> 22;
			r9FromRealInputs = (int32_t) ((uint32_t) r9FromRealInputs + ((uint32_t) realCurByte << 1));
			gsShadowLogf("call %d preSample[%d]: r7=%X ip=%X r6=%X real_r9=%X computed=%08X", logIdx, ps,
				gsPreSample[ps][0], gsPreSample[ps][1], gsPreSample[ps][2], gsPreSample[ps][3],
				(uint32_t) r9FromRealInputs);
		}
	}
	if (gsTypeFixFpArmedThisCall && gsTypeFixFpSeen) {
		++gsTypeFixFpProbeCount;
		gsShadowLogf("call %d TYPEFIX-FP#%d: real_r11(fp)=%X real_sl(byte-word)=%X real_r3=%X", logIdx,
			gsTypeFixFpProbeCount - 1, gsTypeFixFpReal, gsTypeFixSlReal, gsTypeFixR3Real);
	}
	if (gsB1ArmedThisCall && landmarksHit == 0x07) {
		++gsBucket1ProbeCount;
		gsShadowLogf("call %d B1PROBE#%d (bucket1 landmarks=07, first-sample checkpoints):", logIdx,
			gsBucket1ProbeCount - 1);
		int b1i;
		for (b1i = 0; b1i < GS_B1_PROBE_ADDR_COUNT; ++b1i) {
			if (gsB1ProbeSeen[b1i]) {
				gsShadowLogf("  pc=%X r3=%X r6=%X r7=%X r9=%X ip=%X r0=%X nzcv=%X", gsB1ProbeAddrs[b1i],
					gsB1ProbeSnap[b1i][0], gsB1ProbeSnap[b1i][1], gsB1ProbeSnap[b1i][2], gsB1ProbeSnap[b1i][3],
					gsB1ProbeSnap[b1i][4], gsB1ProbeSnap[b1i][5], gsB1ProbeFlags[b1i]);
			} else {
				gsShadowLogf("  pc=%X NOT SEEN", gsB1ProbeAddrs[b1i]);
			}
		}
	}
	// Extended from a one-shot-per-session capture to up to GS_SWEEP_CAPTURE_MAX
	// distinct landmarks=07 occurrences, each self-tagged with its own
	// channel's frequency/step/bucket, so different calls can be diffed
	// against each other to separate "constant every call" (structural
	// template bytes) from "tracks this channel's pitch" (the actual patched
	// parameter) -- a single sample can't tell those apart. See STATUS.md,
	// "current investigation" section.
#define GS_SWEEP_CAPTURE_MAX 6
	static int gsSweepCaptureCount = 0;
	if (gsSweepCaptureCount < GS_SWEEP_CAPTURE_MAX && landmarksHit == 0x07) {
		int captureIdx = gsSweepCaptureCount++;
		uint32_t r4chan = regs[4];
		uint32_t frequency = 0, fw = 0;
		uint8_t type = 0;
		if (gba->memory.wram && r4chan >= 0x02000000 && r4chan + 64 <= 0x02040000) {
			const uint8_t* chan = (const uint8_t*) gba->memory.wram + (r4chan - 0x02000000);
			type = chan[1];
			memcpy(&fw, chan + 0x1C, 4);
			memcpy(&frequency, chan + 0x20, 4);
		}
		uint32_t step = regs[12] * frequency;
		int bucket = ((int32_t) (step - 0x1000000u)) >= 0 ? 2 : (((int32_t) (step - 0x800000u)) >= 0 ? 1 : 0);
		// Raw-bytes dump for proper objdump disassembly, instead of hand-
		// decoding opcodes again (proved unreliable twice already -- see
		// STATUS.md). Covers 0x3000800-0x3000870 (112 bytes) -- wider than
		// just the known patched region, in case the patch boundaries
		// themselves were mis-identified. One file per capture (suffixed
		// with the bucket 0/1/2) so different buckets' raw bytes can be
		// diffed directly, not just the decoded register sweep.
		char smfName[64];
		snprintf(smfName, sizeof(smfName), "sdmc:/3ds/mgba/selfmod_dump_b%d_%d.bin", bucket, captureIdx);
		FILE* smf = fopen(smfName, "wb");
		if (smf) {
			fwrite(&gsScratchIwram[0x800], 1, 0x70, smf);
			fclose(smf);
		}
		// Wider dump for the cache-miss dispatch + per-bucket "generator"
		// investigation (STATUS.md, tracing where bucket1's initial r6/ip
		// seed comes from): covers 0x30007C0-0x3000980 (the cache-check
		// block around 0x30007e4-0x3000820, the 3 bucket-selector literal
		// addresses 0x30008D4/0x30008EC/0x3000904, and the already-known
		// loop at 0x3000820 onward for context), taken from the SAME scratch
		// IWRAM copy gsShadowRun already made at function entry -- this is
		// the real memory state at the exact moment of this landmarks=07
		// call, not a separate/later snapshot.
		char dispName[64];
		snprintf(dispName, sizeof(dispName), "sdmc:/3ds/mgba/dispatch_dump_b%d_%d.bin", bucket, captureIdx);
		FILE* df = fopen(dispName, "wb");
		if (df) {
			// Extended further back (was 0x7C0) after the dispatch mechanism
			// was fully decoded: r6 going into the cache-miss copy sequence
			// is preserved unchanged (pushed at 0x30007F4, popped at
			// 0x3000818), so its real origin is in code before 0x30007C0,
			// not yet captured. GS_TRUSTED_LOW is 0x03000720, so start there.
			fwrite(&gsScratchIwram[0x720], 1, 0x260, df);
			fclose(df);
		}
		gsShadowLogf("call %d capture#%d landmarks=%02X bucket=%d chan=%X type=%02X freq=%X fw=%X step=%X SWEEP:",
			logIdx, captureIdx, landmarksHit, bucket, r4chan, type, frequency, fw, step);
		int sw;
		for (sw = 0; sw < GS_SWEEP_ADDR_COUNT; ++sw) {
			if (gsSweepSeen[sw]) {
				gsShadowLogf("  pc=%X(seen) r0=%X r1=%X r2=%X r6=%X r9=%X sl=%X", gsSweepAddrs[sw],
					gsSweepSnap[sw][0], gsSweepSnap[sw][1], gsSweepSnap[sw][2], gsSweepSnap[sw][3],
					gsSweepSnap[sw][4], gsSweepSnap[sw][5]);
			}
		}
	}
	memcpy(predictedAccum, &gsScratchIwram[0xDF8], GS_SHADOW_SAMPLES * 4);
	return true;
}
#endif // GS_DIAGNOSTICS

// ---- The actual fast-port candidate: a native C reimplementation of the
// now hardware-validated algorithm (see STATUS.md "Resolved: 44/44
// matched" entry), using plain C arithmetic instead of ARM instruction
// dispatch -- this is the part that would eventually need to be fast
// enough to replace interpreted execution. Cross-validated here against
// the already-hardware-proven armTable replay (gsShadowRun) rather than
// directly against real hardware again, since that replay is now a
// trusted local reference and doesn't cost another device round-trip.
//
// First attempt tried to replicate a theorized ARM quirk as "skip the
// accumulate (`mlane`) when the most recently fetched delta was exactly
// zero" -- that was wrong and reverted: `mlane` skipping is value-
// transparent (it only ever skips adding fp*0, which changes nothing), so
// it was removed. The REAL quirk is one level up: the PRODUCT step
// (`mul`/`mulne`, confirmed via disassembly at 0x3000824-0x3000890) is
// itself conditionally skipped, leaving r9 holding the previous sample's
// fully-processed (post asr+add) value, which this sample's own
// (unconditional) asr+add then reprocess -- see the comment on `r9reg`
// below for the exact gating rule. Also caught here: left-shifting a
// possibly-negative int32_t (`curByte << 1`) is undefined behavior in C,
// unlike ARM's LSL which doesn't care about sign -- shift the unsigned bit
// pattern instead.
#ifdef GS_DIAGNOSTICS
static int32_t gsFastDebugDelta[GS_SHADOW_SAMPLES];
static bool gsFastDebugPl[GS_SHADOW_SAMPLES];
static bool gsFastDebugWanted = false;
static uint32_t gsFastDebugFreshR9[GS_SHADOW_SAMPLES];
static uint32_t gsFastDebugStaleR9[GS_SHADOW_SAMPLES];
static uint32_t gsFastDebugFp;
static int32_t gsFastDebugCurByte[GS_SHADOW_SAMPLES];
static bool gsFastDebugBucket; // true = medium/high bucket formula was used
// Per-sample debug capture for gsSynthBucket1PredictV2, mirroring the
// gsFastDebug* arrays above exactly, so a real mismatch can be inspected
// sample-by-sample instead of re-guessing from disassembly again.
static bool gsB1V2DebugWanted = false;
static int32_t gsB1V2DebugInterpolated[GS_SHADOW_SAMPLES];
static int32_t gsB1V2DebugCurByte[GS_SHADOW_SAMPLES];
static int32_t gsB1V2DebugDelta[GS_SHADOW_SAMPLES];
static bool gsB1V2DebugPl[GS_SHADOW_SAMPLES];
static bool gsB1V2DebugFresh[GS_SHADOW_SAMPLES];
static uint32_t gsB1V2DebugFp;
// Same, for gsSynthBucket2PredictV2.
static bool gsB2V2DebugWanted = false;
static int32_t gsB2V2DebugInterpolated[GS_SHADOW_SAMPLES];
static int32_t gsB2V2DebugCurByte[GS_SHADOW_SAMPLES];
static int32_t gsB2V2DebugDelta[GS_SHADOW_SAMPLES];
static uint32_t gsB2V2DebugByteOffset[GS_SHADOW_SAMPLES];
static bool gsB2V2DebugFresh[GS_SHADOW_SAMPLES];
static uint32_t gsB2V2DebugFp;
#endif // GS_DIAGNOSTICS

// ---- Shadow-validation ONLY for now (see gsEligibilityMatchCount above):
// replicates the real routine's "which pitch-bucket table does this step
// fall into, and does it match the single globally-shared cache" check
// (0x30007c8-0x30007ec) using only entry-time register/memory reads --
// no instruction stepping at all, so if this is correct it's nearly free,
// unlike running gsShadowRun just to find out. Traced by hand from the
// real disassembly:
//
//   30007c8: subs r4,r4,#0x800000          ; r4 = step here, untouched
//            ; since the `mul r4,ip,lr` at 0x3000740 computed it
//   30007cc: lslpl fp,fp,#1                ; pl1 = (step - 0x800000) >= 0
//   30007d0: add r0,pc,#252                ; r0 = 0x30008D4 (constant base,
//            ;   PC-relative: this instruction's address + 8 + 252)
//   30007d4: addpl r0,r0,#24               ; +24 if pl1
//   30007d8: subspl r4,r4,#0x800000        ; only runs if pl1; sets pl2 =
//            ;   (step - 0x1000000) >= 0 when it runs
//   30007dc: addpl r0,r0,#24               ; +24 again if (pl1 && pl2) --
//            ;   when pl1 is false this re-tests pl1's own (false) flags,
//            ;   since subspl above didn't run and didn't touch them
//   30007e4: ldr r2,[pc,#228]              ; r2 = cached value from the
//            ;   fixed IWRAM literal pool slot, 0x30008D0
//   30007e8: cmp r0,r2 / beq 0x300081c     ; eligible (landmarks=05) iff
//            ;   our computed r0 matches that cached value
//
// Three buckets fall out of this: step < 0x800000 -> r0=0x30008D4, fp
// unchanged; 0x800000 <= step < 0x1000000 -> r0=0x30008EC, fp<<=1;
// step >= 0x1000000 -> r0=0x3000904, fp<<=1. NOT yet confirmed: the
// "recompute" (cache-miss) side may involve further subroutines
// (0x3000D0C/0x3000D98/0x3000DF4 branch back to the same loop-exit cleanup
// as the main loop, suggesting dedicated per-bucket coefficient-table
// generators we haven't decoded) -- doesn't matter for correctness of this
// specific check (it only needs to detect the cache HIT case correctly),
// but is noted here since it's the reason this is shadow-validated before
// being trusted for anything real.
// SHADOW-ONLY model for the "Block 1" (ip==0) branch of the type&0x40
// synth routine at 0x3000C8C-0x3000D0C -- a square-wave generator, derived
// from the real disassembly (dumps/full_disasm.txt 0x3000c8c-0x3000d0c).
// Golden Sun's "r3" (currentPointer, chan+0x28) points at a small fixed
// byte table for these channels rather than streaming ROM sample data
// (confirmed: currentPointer never changes call to call). Byte layout
// relative to currentPointer (CP): CP+0 unused by this block (consumed by
// the shared prologue before branching here), CP+1 = signed "ip" selector
// (this model only covers ip==0 -- 2 other blocks exist at 0x3000d18 and
// 0x3000d9c, not modeled), CP+2..CP+5 = the 4 bytes combined with the
// channel's own "count" field (regs[2]) into a per-call phase threshold.
// The per-sample loop compares a phase accumulator (which turns out to be
// literally the channel's "fw" field, chan+0x1C -- confirmed via the real
// epilogue storing r7 back to chan+28 on exit) against that threshold,
// adding or subtracting a fixed amplitude depending on which side of the
// threshold it falls on -- a textbook square/pulse wave. Never wired to
// anything real; only ever compared against gsShadowRun's ground-truth
// replay from gsComputeEligibility's existing type&0x40 diagnostic, which
// already confirmed (and refuted) the "count==0 gates the branch" theory
// this model exists to follow up on.
// reasonOut: 1=wram/r8n bounds, 2=rom bounds (currentPointer bytes),
// 3=ip!=0 (not this block -- caller should gate on this first), 4=iwram/
// mixbuf bounds.
static bool gsSynthBlock1Predict(struct GBA* gba, const uint32_t regs[17], int32_t outAccum[GS_SHADOW_SAMPLES],
	int* reasonOut, uint32_t* outFinalPhase, uint32_t* outFinalCount, uint32_t* outFinalPtr,
	uint32_t* outRawCount, uint32_t* outByteCP3) {
	uint32_t r2count = regs[2];
	uint32_t r3ptr = regs[3]; // currentPointer
	uint32_t r4chan = regs[4];
	uint32_t r5mix = regs[5];
	uint32_t r8n = regs[8];
	uint32_t r11fp = regs[11];
	uint32_t r12divfreq = regs[12];

	if (!gba->memory.wram || r4chan < 0x02000000 || r4chan + 64 > 0x02040000 || r8n != GS_SHADOW_SAMPLES) {
		if (reasonOut) { *reasonOut = 1; }
		return false;
	}
	const uint8_t* chan = (const uint8_t*) gba->memory.wram + (r4chan - 0x02000000);
	uint32_t fw, frequency;
	memcpy(&fw, chan + 0x1C, 4);
	memcpy(&frequency, chan + 0x20, 4);

	if (!gba->memory.rom || r3ptr < 0x08000000 || r3ptr + 6 > 0x08000000 + gba->memory.romSize) {
		if (reasonOut) { *reasonOut = 2; }
		return false;
	}
	const uint8_t* rom = (const uint8_t*) gba->memory.rom + (r3ptr - 0x08000000);
	int8_t ipByte = (int8_t) rom[1]; // CP+1, signed (ldrsb) -- selects which of 3 blocks
	if (ipByte != 0) {
		if (reasonOut) { *reasonOut = 3; }
		return false;
	}
	uint8_t byteCP2 = rom[2];
	uint8_t byteCP3 = rom[3];
	uint8_t byteCP4 = rom[4];
	uint8_t byteCP5 = rom[5];

	if (!gba->memory.iwram || r5mix < 0x03000000 || r5mix + GS_SHADOW_SAMPLES * 4 > 0x03008000) {
		if (reasonOut) { *reasonOut = 4; }
		return false;
	}

	// Precompute the per-call threshold (0x3000c94-0x3000cb8, runs once
	// before the loop):
	uint32_t r2a = r2count + ((uint32_t) byteCP3 << 24); // add r2,r2,r6,lsl#24
	uint32_t r6b = r2a + ((uint32_t) byteCP5 << 24); // adds r6,r2,r6,lsl#24 -- N flag from THIS addition
	bool negative = (r6b & 0x80000000u) != 0;
	if (negative) {
		r6b = ~r6b; // mvnmi r6,r6
	}
	uint32_t sl = r6b >> 8; // lsr sl,r6,#8 (unsigned)
	uint32_t r1v = byteCP4;
	uint32_t r0v = (uint32_t) byteCP2 << 24;
	uint32_t threshold = sl * r1v + r0v; // mla r6,sl,r1,r0

	// Confirmed via a direct real-hardware probe (capturing r4 and the real
	// r7-after-one-sample at pc=0x3000cc4/0x3000cd4): unlike gsFastPredict's
	// main loop, this routine's "r4" is the RAW product with no bit-forcing
	// -- the |0xFF800000 correction is specific to how the main loop's self
	// modified code re-reads r4, not a property of the shared prologue's
	// mul itself. Using the raw step here matched the real delta-per-sample
	// exactly (0x39316E0 for step=0x7262DC, i.e. exactly step<<3).
	uint32_t step = r12divfreq * frequency;
	uint32_t loopStep = step;

	int32_t acc[GS_SHADOW_SAMPLES];
	memcpy(acc, (const uint8_t*) gba->memory.iwram + (r5mix - 0x03000000), sizeof(acc));

	uint32_t phase = fw; // r7 -- confirmed to be chan+0x1C via the real epilogue's "str r7,[r4,#28]"
	uint32_t fpShifted = r11fp << 6;
	int i;
	for (i = 0; i < GS_SHADOW_SAMPLES; ++i) {
		if (phase < threshold) { // cmp r7,r6 + addcc (CC = unsigned less-than)
			acc[i] = (int32_t) ((uint32_t) acc[i] + fpShifted);
		} else { // subcs (CS = unsigned >=)
			acc[i] = (int32_t) ((uint32_t) acc[i] - fpShifted);
		}
		phase = phase + (loopStep << 3); // adds r7,r7,r4,lsl#3
	}
	memcpy(outAccum, acc, sizeof(acc));
	// Real epilogue (0x300096c-0x3000ad0, shared with the main loop's exit
	// path -- Block1's own loop at 0x3000cbc-0x3000d08 has no epilogue of its
	// own, it just falls into this via "b 0x300096c"):
	//   sub r3,r3,#1 ; pop {r4,r9,ip} ; str r7,[r4,#28] ; b 0x3000acc
	//   0x3000acc: str r2,[r4,#24] ; 0x3000ad0: str r3,[r4,#40]
	// i.e. chan+0x1C(fw)=r7(final phase), chan+0x18(count)=r2 (the ONE-TIME
	// precompute r2a from above, never touched again inside the loop body --
	// r2 only appears as a read source there, confirmed from the
	// disassembly), chan+0x28(currentPointer)=r3-1. NOT yet confirmed against
	// real hardware (unlike the accumulator math above, which is) -- these
	// 3 outputs exist solely for gsJumpValidationPrepareBlock1/CheckBlock1 to
	// shadow-validate before anything real ever uses them.
	if (outFinalPhase) { *outFinalPhase = phase; }
	if (outFinalCount) { *outFinalCount = r2a; }
	// FIX (confirmed via gsJumpValidationPrepareBlock1/CheckBlock1 real-hardware
	// data): real written-back currentPointer == r3ptr unchanged, NOT r3ptr-1,
	// the exact same "sub r3,r3,#1 cancels an earlier +1" pattern already found
	// for the landmarks=05 main-loop path (see gsJumpValidationPrepare's own
	// comment) -- every one of the first 20+ real mismatches showed real ==
	// (this formula's old r3ptr-1 prediction) + 1 exactly, with zero exceptions.
	if (outFinalPtr) { *outFinalPtr = r3ptr; }
	if (outRawCount) { *outRawCount = r2count; }
	if (outByteCP3) { *outByteCP3 = byteCP3; }
	return true;
}

// SHADOW-ONLY model for "Block 2" (ipByte==1) of the type&0x40 synth
// routine, at 0x3000D18-0x3000D98 -- derived from the real disassembly
// (dumps/full_disasm.txt 0x3000d10-0x3000d98). Much more complex than
// Block1: a recursive filter/noise-style generator where "r2" (initialized
// to the raw count field, regs[2], completely unprocessed -- the Block1-only
// precompute at 0x3000c94-0x3000cb8 is skipped entirely via the branch at
// 0x3000c90 when ipByte!=0) carries forward from one sample to the next
// across the WHOLE 352-sample call (not just within a group of 4, unlike
// the phase accumulator). Each sample: advance phase first (same raw
// step<<3 as Block1, confirmed shared), derive a scratch value from the new
// phase, mix it half-and-half with the carried "r2" (arithmetic shift,
// sign-preserving), and ONLY IF that new r2 is nonzero multiply-accumulate
// it into the output (mlane -- if the real hardware's r2 lands on exactly
// zero, that sample's accumulator slot is left completely untouched, not
// even zeroed). "fp" (amplitude) is pre-halved and masked (bic ...,#0xFF00)
// before the loop, unlike Block1's raw fp.
// reasonOut: 1=wram/r8n bounds, 2=rom bounds, 3=ipByte!=1 (not this block),
// 4=iwram/mixbuf bounds.
#ifdef GS_DIAGNOSTICS
static bool gsSynthBlock2Predict(struct GBA* gba, const uint32_t regs[17], int32_t outAccum[GS_SHADOW_SAMPLES],
	int* reasonOut) {
	uint32_t r2count = regs[2];
	uint32_t r3ptr = regs[3]; // currentPointer
	uint32_t r4chan = regs[4];
	uint32_t r5mix = regs[5];
	uint32_t r8n = regs[8];
	uint32_t r11fp = regs[11];
	uint32_t r12divfreq = regs[12];

	if (!gba->memory.wram || r4chan < 0x02000000 || r4chan + 64 > 0x02040000 || r8n != GS_SHADOW_SAMPLES) {
		if (reasonOut) { *reasonOut = 1; }
		return false;
	}
	const uint8_t* chan = (const uint8_t*) gba->memory.wram + (r4chan - 0x02000000);
	uint32_t fw, frequency;
	memcpy(&fw, chan + 0x1C, 4);
	memcpy(&frequency, chan + 0x20, 4);

	if (!gba->memory.rom || r3ptr < 0x08000000 || r3ptr + 2 > 0x08000000 + gba->memory.romSize) {
		if (reasonOut) { *reasonOut = 2; }
		return false;
	}
	const uint8_t* rom = (const uint8_t*) gba->memory.rom + (r3ptr - 0x08000000);
	int8_t ipByte = (int8_t) rom[1]; // CP+1, signed (ldrsb)
	if (ipByte != 1) {
		if (reasonOut) { *reasonOut = 3; }
		return false;
	}

	if (!gba->memory.iwram || r5mix < 0x03000000 || r5mix + GS_SHADOW_SAMPLES * 4 > 0x03008000) {
		if (reasonOut) { *reasonOut = 4; }
		return false;
	}

	// Precompute (0x3000d18-0x3000d24, runs once before the loop):
	uint32_t fp2 = (r11fp >> 1) & ~(uint32_t) 0xFF00u; // lsr fp,fp,#1 ; bic fp,fp,#0xFF00
	const uint32_t ipConst = 112; // mov ip,#112 -- a fixed constant for the whole loop, NOT the block selector anymore
	uint32_t step = r12divfreq * frequency; // same raw product as Block1 (no bit-forcing -- confirmed via probe)

	int32_t acc[GS_SHADOW_SAMPLES];
	memcpy(acc, (const uint8_t*) gba->memory.iwram + (r5mix - 0x03000000), sizeof(acc));

	uint32_t phase = fw; // r7
	uint32_t r2 = r2count; // carried recursively across ALL 352 samples, untouched by any Block1-only precompute
	int i;
	for (i = 0; i < GS_SHADOW_SAMPLES; ++i) {
		phase = phase + (step << 3); // adds r7,r7,r4,lsl#3 -- advances BEFORE use, unlike Block1
		uint32_t r9 = ((phase >> 24) - ipConst); // rsb r9,ip,r7,lsr#24
		uint32_t r6tmp = phase << 1; // lsl r6,r7,#1
		r9 = r9 - (r6tmp >> 27); // sub r9,r9,r6,lsr#27
		uint32_t r2new = r9 + (uint32_t) (((int32_t) r2) >> 1); // adds r2,r9,r2,asr#1 (sign-preserving shift)
		r2 = r2new;
		if (r2new != 0) { // mlane -- only if the result is nonzero
			acc[i] = (int32_t) ((uint32_t) acc[i] + fp2 * r2new);
		}
		// else: leave acc[i] completely untouched (not even zeroed) --
		// matches the real mlane being skipped entirely, not just a no-op add.
	}
	memcpy(outAccum, acc, sizeof(acc));
	return true;
}

// SHADOW-ONLY (see gsSynthBlock1Predict and where these are incremented,
// inside gsComputeEligibility's existing type&0x40 diagnostic): never read
// by anything that affects real behavior, only reported in gsShadowDump.
static int gsSynthBlock1Attempts = 0;
static int gsSynthBlock1Match = 0;
static int gsSynthBlock1Mismatch = 0;
static int gsSynthBlock1Declined[5] = {0}; // indices 1-4 used, see gsSynthBlock1Predict's reasonOut
static int gsSynthBlock2Attempts = 0;
static int gsSynthBlock2Match = 0;
static int gsSynthBlock2Mismatch = 0;
static int gsSynthBlock2Declined[5] = {0}; // indices 1-4 used, see gsSynthBlock2Predict's reasonOut
#endif // GS_DIAGNOSTICS

// SHADOW-ONLY, independent candidate for the landmarks=07/bucket-1 case,
// never wired to anything real. Derived 2026-10-16 directly from a real
// register capture of the shared prologue (0x3000744-0x3000754, dumped via
// the extended dispatch_dump_bX_N.bin captures, see STATUS.md "BREAKTHROUGH
// #2") rather than fit numerically to a handful of observed samples the way
// the existing gsFastPredict's gsMediumOrHighBucket branch was. Differs from
// that branch in two concrete ways: (1) the seed values -- r6(curByte) and
// ip(delta) come from literally reading 2 raw ROM bytes at the channel's
// currentPointer, exactly like the low-bucket/landmarks=05 path already
// does, not from any pre-doubled/pre-scaled value; (2) the interpolation
// formula itself -- `curByte + (phase*delta >> 23)`, no `<<1` doubling of
// curByte, matching the literal disassembly at 0x3000828
// (`adds r9,r6,r9,asr#23`) with no unaccounted-for scale factor. Only
// handles bucket 1 specifically (0x800000 <= step < 0x1000000); bucket 2 not
// captured yet. Run in parallel with the existing branch (both compared
// against the same gsShadowRun ground truth) to let real data settle which
// formula is actually correct, instead of guessing.
//
// NOTE: deliberately NOT wrapped in #ifdef GS_DIAGNOSTICS (unlike the other
// synth/candidate functions in this file) -- confirmed 2026-10-17 (4016/4016
// write-back matches, 0 mismatches, after excluding the loop-restart case
// below) and now used by the real jump (gsTryRealJumpBucket1), which must
// compile in the clean production build too. The #ifdef GS_DIAGNOSTICS
// blocks INSIDE this function (debug capture arrays) stay conditional --
// only the function itself needs to always exist.
static bool gsSynthBucket1PredictV2(struct GBA* gba, const uint32_t regs[17], int32_t outAccum[GS_SHADOW_SAMPLES],
	int* reasonOut, uint32_t* outFinalPhase, uint32_t* outFinalRomPos) {
	uint32_t r2count = regs[2];
	uint32_t r3ptr = regs[3];
	uint32_t r4chan = regs[4];
	uint32_t r5mix = regs[5];
	uint32_t r8n = regs[8];
	uint32_t r11fp = regs[11];
	uint32_t r12divfreq = regs[12];

	if (r2count == 0 || r8n != GS_SHADOW_SAMPLES) {
		if (reasonOut) { *reasonOut = 1; }
		return false;
	}
	if (!gba->memory.wram || r4chan < 0x02000000 || r4chan + 64 > 0x02040000) {
		if (reasonOut) { *reasonOut = 2; }
		return false;
	}
	const uint8_t* chan = (const uint8_t*) gba->memory.wram + (r4chan - 0x02000000);
	uint8_t type = chan[1];
	if (type & 0x08) {
		if (reasonOut) { *reasonOut = 3; }
		return false;
	}

	uint32_t fw, frequency;
	memcpy(&fw, chan + 0x1C, 4);
	memcpy(&frequency, chan + 0x20, 4);
	uint32_t step = r12divfreq * frequency;
	bool pl1 = ((int32_t) (step - 0x800000u)) >= 0;
	bool pl2 = ((int32_t) (step - 0x1000000u)) >= 0;
	if (!pl1 || pl2) { // not bucket 1
		if (reasonOut) { *reasonOut = 5; }
		return false;
	}
	uint32_t loopStep = step | 0xFF800000u;

	if (!gba->memory.rom || r3ptr < 0x08000000 || r3ptr + 2 > 0x08000000 + gba->memory.romSize) {
		if (reasonOut) { *reasonOut = 4; }
		return false;
	}
	const int8_t* rom = (const int8_t*) gba->memory.rom;
	int32_t curByte = rom[r3ptr - 0x08000000]; // ldrsb r6,[r3],#1
	int32_t afterByte = rom[r3ptr - 0x08000000 + 1]; // ldrsb ip,[r3]
	uint32_t romPos = r3ptr + 1;
	int32_t delta = afterByte - curByte; // sub ip,ip,r6

	if (!gba->memory.iwram || r5mix < 0x03000000 || r5mix + GS_SHADOW_SAMPLES * 4 > 0x03008000) {
		if (reasonOut) { *reasonOut = 6; }
		return false;
	}

	uint32_t carry = r11fp & 1;
	uint32_t fp = ((r11fp >> 1) + 0x8000 + carry) & ~(uint32_t) 0xFF00;
	// EMPIRICAL CORRECTION (2026-10-16): with `interpolated` independently
	// confirmed exact against real registers (gsB1ProbeSnap, both fresh
	// samples hand-verified bit-for-bit), the real accumulator delta (read
	// directly via the new r0-before/r0-after probe around the real mlane)
	// divided by `interpolated` gives the real fp the hardware actually
	// used -- consistently exactly 2x this formula's result, across every
	// real sample checked. Not yet root-caused (unclear whether r11 itself
	// gets rewritten somewhere between the shared prologue and the bucket1
	// loop, or something else), but the real ratio is unambiguous and
	// reproducible -- same evidence-over-explanation standard this file
	// already applies elsewhere (e.g. the stack-check carry-flag force).
	fp = fp * 2;

	int32_t acc[GS_SHADOW_SAMPLES];
	memcpy(acc, (const uint8_t*) gba->memory.iwram + (r5mix - 0x03000000), sizeof(acc));

	uint32_t phase = fw;
	int32_t r9reg = 0;
	bool nextFresh = true;
#ifdef GS_DIAGNOSTICS
	if (gsB1V2DebugWanted) {
		gsB1V2DebugFp = fp;
	}
#endif
	int i;
	for (i = 0; i < GS_SHADOW_SAMPLES; ++i) {
		bool freshThisSample = (i % 4 == 0) ? true : nextFresh;
		if (freshThisSample) {
			r9reg = (int32_t) ((uint32_t) phase * (uint32_t) delta); // mul/mulne r9,r7,ip
		}
		// REVERTED (2026-10-16): the shift22+double "correction" was itself
		// wrong -- hand-verifying the literal asr#23/no-double formula
		// against REAL captured registers across 2 consecutive real samples
		// (gsB1ProbeSnap, now extended to all 4 unrolled groups, see
		// STATUS.md) confirms it matches the real r9 register EXACTLY both
		// times (sample 0: curByte=0,raw=0 -> r9=0, matched; sample 1:
		// curByte=1,raw=0xFD8CE978 -> r9=-4, matched by hand-calculation
		// too). So the interpolation formula was right all along -- back to
		// the literal reading. The real 2x gap seen in the V1 experiment
		// must be in `fp` instead (see the new r11 probe capture below).
		int32_t interpolated = (int32_t) ((uint32_t) curByte + (uint32_t) (r9reg >> 23));
		r9reg = interpolated; // persists for next stale iteration (same role as before)
		int32_t extrapolated = (int32_t) ((uint32_t) delta + (uint32_t) curByte); // add r6,ip,r6 (unconditional)
		if (interpolated != 0) { // mlane -- this adds' own Z flag
			acc[i] = (int32_t) ((uint32_t) acc[i] + (uint32_t) fp * (uint32_t) interpolated);
		}
#ifdef GS_DIAGNOSTICS
		if (gsB1V2DebugWanted) {
			gsB1V2DebugInterpolated[i] = interpolated;
			gsB1V2DebugCurByte[i] = curByte;
			gsB1V2DebugFresh[i] = freshThisSample;
		}
#endif
		uint32_t newPhase = phase + loopStep; // adds r7,r7,r4
		bool pl = ((int32_t) newPhase) >= 0;
		phase = newPhase;
		if (pl) {
			romPos += 1;
			if (romPos < 0x08000000 || romPos + 1 > 0x08000000 + gba->memory.romSize) {
				if (reasonOut) { *reasonOut = 7; }
				return false;
			}
			curByte = rom[romPos - 0x08000000]; // ldrsbpl r6,[r3,#1]!
		} else {
			curByte = extrapolated;
		}
		romPos += 1; // ldrsb ip,[r3,#1]! -- unconditional
		if (romPos < 0x08000000 || romPos + 1 > 0x08000000 + gba->memory.romSize) {
			if (reasonOut) { *reasonOut = 7; }
			return false;
		}
		int32_t freshlyFetched = rom[romPos - 0x08000000];
		delta = freshlyFetched - curByte; // subs ip,ip,r6
		nextFresh = (delta != 0);
#ifdef GS_DIAGNOSTICS
		if (gsB1V2DebugWanted) {
			gsB1V2DebugPl[i] = pl;
			gsB1V2DebugDelta[i] = delta;
		}
#endif
		phase = phase & ~0xFF800000u; // bic r7,r7,r2,asr#1
	}
	memcpy(outAccum, acc, sizeof(acc));
	if (outFinalPhase) { *outFinalPhase = phase; }
	// NOT pre-adjusted by -1 or any other offset (unlike gsFastPredict's own
	// finalRomPos) -- deliberately raw, so the write-back validator below can
	// empirically discover the right adjustment (if any) against real
	// hardware, same discipline as everything else figured out today rather
	// than assuming the landmarks=05 path's own -1 convention transfers.
	if (outFinalRomPos) { *outFinalRomPos = romPos; }
	return true;
}

// RESOLVED (2026-10-17): bucket 2 (step >= 0x1000000, high pitch), 118/118
// real-session matches (100%) -- see STATUS.md "bucket 2 mixer formula
// fully cracked". No longer diagnostics-only (moved out of
// #ifdef GS_DIAGNOSTICS) since it's headed for the real jump like bucket 1
// and TypeFix. Structurally different from bucket 1: no conditional fetch
// at all -- `add r7,r7,r4` (phase advance) happens BEFORE the fetch this
// time, then `lsr ip,r7,#23` computes how many whole ROM bytes the phase
// crossed this sample (a LOGICAL shift of the not-yet-masked phase, which
// can be more than 1 at these high pitches), and `ldrsb r6,[r3,ip]!`
// advances the ROM pointer by that many bytes unconditionally. `loopStep`
// is raw `step` (confirmed NOT OR'd with 0xFF800000 -- that was bucket 1's
// own quirk, not universal), and the second `ldrsb` (delta lookahead) is a
// one-byte peek that does NOT persist into the next sample's romPos base
// (both confirmed by hand-simulating against real ROM + real per-sample
// accumulator ground truth). `fp*2` (shared with bucket 1) is confirmed
// correct too.
static bool gsSynthBucket2PredictV2(struct GBA* gba, const uint32_t regs[17], int32_t outAccum[GS_SHADOW_SAMPLES],
	int* reasonOut, uint32_t* outFinalPhase, uint32_t* outFinalRomPos) {
	uint32_t r2count = regs[2];
	uint32_t r3ptr = regs[3];
	uint32_t r4chan = regs[4];
	uint32_t r5mix = regs[5];
	uint32_t r8n = regs[8];
	uint32_t r11fp = regs[11];
	uint32_t r12divfreq = regs[12];

	if (r2count == 0 || r8n != GS_SHADOW_SAMPLES) {
		if (reasonOut) { *reasonOut = 1; }
		return false;
	}
	if (!gba->memory.wram || r4chan < 0x02000000 || r4chan + 64 > 0x02040000) {
		if (reasonOut) { *reasonOut = 2; }
		return false;
	}
	const uint8_t* chan = (const uint8_t*) gba->memory.wram + (r4chan - 0x02000000);
	uint8_t type = chan[1];
	if (type & 0x08) {
		if (reasonOut) { *reasonOut = 3; }
		return false;
	}

	uint32_t fw, frequency;
	memcpy(&fw, chan + 0x1C, 4);
	memcpy(&frequency, chan + 0x20, 4);
	uint32_t step = r12divfreq * frequency;
	bool pl2 = ((int32_t) (step - 0x1000000u)) >= 0;
	if (!pl2) { // not bucket 2
		if (reasonOut) { *reasonOut = 5; }
		return false;
	}
	// RE-REVERTED (2026-10-17): the real-r4 capture (0xFFBC7983, matching the
	// OR) was real, but comparing TWO different captured channels against
	// actual ROM bytes settled which one is representative -- for chan
	// 2003220 (frequency=0xB682, r12divfreq=0x18F), raw step=0x011C749E
	// (just above the 0x1000000 bucket-2 floor) gives byteOffset~2-3/sample,
	// which EXACTLY matches the real romPos advance rate measured against
	// the actual ROM window (flat -1 region for 58 bytes, matching ~27
	// samples at this rate -- see bucket2_full_1.log/bucket2_rom_1.bin). The
	// OR would have inflated this step to ~0xFF9C749E, giving a nonsensical
	// byteOffset. Chan 2003120's 0xFFBC7983 is presumably a genuinely
	// extreme pitch where raw step itself is already huge (not an OR
	// artifact) -- a case this formula doesn't claim to cover yet. Using
	// raw step, matching the common case confirmed against real ROM data.
	uint32_t loopStep = step;

	if (!gba->memory.rom || r3ptr < 0x08000000 || r3ptr + 2 > 0x08000000 + gba->memory.romSize) {
		if (reasonOut) { *reasonOut = 4; }
		return false;
	}
	const int8_t* rom = (const int8_t*) gba->memory.rom;
	int32_t curByte = rom[r3ptr - 0x08000000]; // ldrsb r6,[r3],#1 (shared prologue)
	int32_t afterByte = rom[r3ptr - 0x08000000 + 1]; // ldrsb ip,[r3]
	// CORRECTED (2026-10-17): was `r3ptr + 1` (assumed the prologue's own
	// post-increment carries over as the loop's base) -- a direct capture of
	// real fw (0x7AF80) for a known-mismatching call let the s0->s1
	// byteOffset be checked unambiguously: with that real fw, `newPhase =
	// fw+step` floors to 2 either way (so byteOffset itself was never wrong),
	// but real_interp[1] only matches ROM[r3ptr+byteOffset] (=ROM[2]=59),
	// not ROM[r3ptr+1+byteOffset] (=ROM[3]=62) -- i.e. the loop's own first
	// fetch is relative to r3ptr directly, not r3ptr+1. The prologue's
	// advanced r3 apparently isn't what feeds the loop's base after all.
	uint32_t romPos = r3ptr;
	int32_t delta = afterByte - curByte; // sub ip,ip,r6

	if (!gba->memory.iwram || r5mix < 0x03000000 || r5mix + GS_SHADOW_SAMPLES * 4 > 0x03008000) {
		if (reasonOut) { *reasonOut = 6; }
		return false;
	}

	uint32_t carry = r11fp & 1;
	uint32_t fp = ((r11fp >> 1) + 0x8000 + carry) & ~(uint32_t) 0xFF00;
	fp = fp * 2; // same empirical correction as bucket 1 -- unverified for bucket 2 specifically

	int32_t acc[GS_SHADOW_SAMPLES];
	memcpy(acc, (const uint8_t*) gba->memory.iwram + (r5mix - 0x03000000), sizeof(acc));

	uint32_t phase = fw;
	int32_t r9reg = 0;
	bool nextFresh = true;
#ifdef GS_DIAGNOSTICS
	if (gsB2V2DebugWanted) {
		gsB2V2DebugFp = fp;
	}
#endif
	int i;
	for (i = 0; i < GS_SHADOW_SAMPLES; ++i) {
		bool freshThisSample = (i % 4 == 0) ? true : nextFresh;
		if (freshThisSample) {
			r9reg = (int32_t) ((uint32_t) phase * (uint32_t) delta); // mul/mulne r9,r7,ip
		}
		int32_t interpolated = (int32_t) ((uint32_t) curByte + (uint32_t) (r9reg >> 23)); // adds r9,r6,r9,asr#23
		r9reg = interpolated; // persists for next stale iteration
		if (interpolated != 0) { // mlane
			acc[i] = (int32_t) ((uint32_t) acc[i] + (uint32_t) fp * (uint32_t) interpolated);
		}
#ifdef GS_DIAGNOSTICS
		if (gsB2V2DebugWanted) {
			gsB2V2DebugInterpolated[i] = interpolated;
			gsB2V2DebugCurByte[i] = curByte;
			gsB2V2DebugFresh[i] = freshThisSample;
		}
#endif
		uint32_t newPhase = phase + loopStep; // add r7,r7,r4 -- BEFORE the fetch this time, unlike bucket 1
		phase = newPhase;
		uint32_t byteOffset = newPhase >> 23; // lsr ip,r7,#23 -- LOGICAL shift of the not-yet-masked phase
#ifdef GS_DIAGNOSTICS
		if (gsB2V2DebugWanted) {
			gsB2V2DebugByteOffset[i] = byteOffset;
		}
#endif
		romPos += byteOffset;
		if (romPos < 0x08000000 || romPos + 2 > 0x08000000 + gba->memory.romSize) {
			if (reasonOut) { *reasonOut = 7; }
			return false;
		}
		curByte = rom[romPos - 0x08000000]; // ldrsb r6,[r3,ip]!
		// CORRECTED (2026-10-17): the disassembly shows BOTH ldrsb's using
		// post-indexed writeback ("!"), so romPos persisting +1 from the
		// second fetch seemed structurally right -- but real romPos only
		// ever advances by byteOffset per sample, not byteOffset+1,
		// confirmed by hand-simulating this exact formula against a real
		// ROM window (flat region, 58 bytes) and comparing: this formula
		// reached the ramp at sample 19, real data only reaches it at
		// sample 27 -- 59/19=3.1 (matches byteOffset_avg+1) vs 59/27=2.2
		// (matches byteOffset_avg alone) exactly. So the second fetch is a
		// one-byte lookahead that does NOT persist into the next sample's
		// base, whatever the real mechanism behind that turns out to be.
		int32_t freshlyFetched = rom[romPos - 0x08000000 + 1]; // ldrsb ip,[r3,#1]! -- peek only, not persisted
		delta = freshlyFetched - curByte; // subs ip,ip,r6
		nextFresh = (delta != 0);
#ifdef GS_DIAGNOSTICS
		if (gsB2V2DebugWanted) {
			gsB2V2DebugDelta[i] = delta;
		}
#endif
		phase = phase & ~0xFF800000u; // bic r7,r7,r2,asr#1
	}
	memcpy(outAccum, acc, sizeof(acc));
	if (outFinalPhase) { *outFinalPhase = phase; }
	// NOT pre-adjusted by -1 or any other offset -- deliberately raw, same
	// discipline as bucket 1's own outFinalRomPos (let the write-back
	// validator discover the right adjustment, if any, empirically).
	if (outFinalRomPos) { *outFinalRomPos = romPos; }
	return true;
}

// TONEDATA_TYPE_FIX model (type&0x08 channels, fixed-frequency/no-resampling
// playback) -- brand new territory, derived 2026-10-17 from a real raw-bytes
// capture at 0x3000A20-0x3000AE0 (see STATUS.md). Not wrapped in
// #ifdef GS_DIAGNOSTICS since it's headed for the real jump like bucket 1's
// equivalent. Much simpler algorithm than the resampled paths: no phase
// accumulator at all, just reads 4 raw ROM bytes at a time (`ldm r3!,{sl}`)
// and accumulates each one directly (`mla`, skipped when the byte is exactly
// 0, same skip-on-zero pattern as every other path in this file) -- scaled
// by `fp` with NO extra factor (unlike bucket 1's confirmed-but-unexplained
// `*2`). One real structural quirk confirmed from the disassembly: within
// each 4-byte group, the OUTPUT order is reversed relative to ROM order --
// the byte at offset+3 feeds the EARLIEST output sample of the group, down
// to the byte at offset+0 feeding the latest. Exclusion (same discipline as
// everywhere else): only handles the common case where `count` (regs[2])
// is already >= GS_SHADOW_SAMPLES, i.e. this call doesn't cross a
// loop/note-end boundary -- that case branches to an unmodeled address
// (0x30009a8) this file has no data on yet.
// reasonOut: 1=wram/r8n bounds, 2=rom bounds, 3=not type&0x08 (or is also
// type&0x40), 4=iwram/mixbuf bounds, 5=count<GS_SHADOW_SAMPLES (loop/end
// case, unmodeled).
static bool gsSynthTypeFixPredict(struct GBA* gba, const uint32_t regs[17], int32_t outAccum[GS_SHADOW_SAMPLES],
	int* reasonOut, uint32_t* outFinalCount, uint32_t* outFinalPtr) {
	uint32_t r2count = regs[2];
	uint32_t r3ptr = regs[3];
	uint32_t r4chan = regs[4];
	uint32_t r5mix = regs[5];
	uint32_t r8n = regs[8];
	uint32_t r11fp = regs[11];

	if (!gba->memory.wram || r4chan < 0x02000000 || r4chan + 64 > 0x02040000 || r8n != GS_SHADOW_SAMPLES) {
		if (reasonOut) { *reasonOut = 1; }
		return false;
	}
	const uint8_t* chan = (const uint8_t*) gba->memory.wram + (r4chan - 0x02000000);
	uint8_t type = chan[1];
	if (!(type & 0x08) || (type & 0x40)) {
		if (reasonOut) { *reasonOut = 3; }
		return false;
	}
	if (r2count < GS_SHADOW_SAMPLES) {
		if (reasonOut) { *reasonOut = 5; }
		return false;
	}
	if (!gba->memory.rom || r3ptr < 0x08000000 || r3ptr + GS_SHADOW_SAMPLES > 0x08000000 + gba->memory.romSize) {
		if (reasonOut) { *reasonOut = 2; }
		return false;
	}
	if (!gba->memory.iwram || r5mix < 0x03000000 || r5mix + GS_SHADOW_SAMPLES * 4 > 0x03008000) {
		if (reasonOut) { *reasonOut = 4; }
		return false;
	}
	const int8_t* rom = (const int8_t*) gba->memory.rom + (r3ptr - 0x08000000);
	// CORRECTED (2026-10-17, real-CPU register capture): entry r11 (regs[11])
	// matches the REAL fp consumed by the mla loop EXACTLY, byte for byte
	// (confirmed via gsCaptureTypeFixFp at pc==0x3000A64, right before the
	// first real `mlane`) -- no shift/adc/bic transform at all, unlike the
	// resampled paths. TypeFix evidently never runs the shared prologue's fp
	// computation (confirmed separately: it never reaches pc==0x3000764
	// either -- it has its own entry, not just its own exit). The earlier
	// "transform + *2" formula was fit to a smaller sample and only
	// coincidentally landed close (hence the clean but wrong 31/32 ratio).
	uint32_t fp = r11fp;

	int32_t acc[GS_SHADOW_SAMPLES];
	memcpy(acc, (const uint8_t*) gba->memory.iwram + (r5mix - 0x03000000), sizeof(acc));
	// CORRECTED (2026-10-17): re-derived the shift sequence by hand more
	// carefully -- `lsls r6,sl,#24` then `asrs r6,r6,#24` actually isolates
	// bits 0-7 of `sl` (the LEAST significant/FIRST byte in memory, since
	// shifting left by 24 pushes bit 7 up to bit 31 and discards everything
	// above, then the arithmetic right-shift brings it back down with sign
	// extension) -- NOT the last byte as first assumed. Order is natural,
	// not reversed: offset+0 -> acc[i+0], +1 -> acc[i+1], +2 -> acc[i+2],
	// +3 -> acc[i+3].
	int i;
	for (i = 0; i < GS_SHADOW_SAMPLES; i += 4) {
		int32_t b0 = rom[i + 0];
		int32_t b1 = rom[i + 1];
		int32_t b2 = rom[i + 2];
		int32_t b3 = rom[i + 3];
		if (b0 != 0) { acc[i + 0] = (int32_t) ((uint32_t) acc[i + 0] + (uint32_t) fp * (uint32_t) b0); }
		if (b1 != 0) { acc[i + 1] = (int32_t) ((uint32_t) acc[i + 1] + (uint32_t) fp * (uint32_t) b1); }
		if (b2 != 0) { acc[i + 2] = (int32_t) ((uint32_t) acc[i + 2] + (uint32_t) fp * (uint32_t) b2); }
		if (b3 != 0) { acc[i + 3] = (int32_t) ((uint32_t) acc[i + 3] + (uint32_t) fp * (uint32_t) b3); }
	}
	memcpy(outAccum, acc, sizeof(acc));
	// Write-back: NOT yet confirmed against real hardware (same caveat every
	// other new path in this file carried before its own write-back
	// validation round) -- `fw` deliberately not touched/output at all here
	// (this path's disassembly never reads or writes chan+0x1C, consistent
	// with having no phase concept), `count`/`currentPointer` are the
	// straightforward already-advanced values, unlike the other 3 paths'
	// surprising "unchanged pointer" convention.
	if (outFinalCount) { *outFinalCount = r2count - GS_SHADOW_SAMPLES; }
	// CORRECTED (2026-10-17, first real write-back session): real ptr ==
	// entry r3ptr UNCHANGED, despite the disassembly clearly advancing r3
	// throughout the loop -- confirmed exact (real = naive-prediction - 352)
	// across multiple real calls. Same "cancellation" convention already
	// found for all 3 other paths in this file; don't know the mechanism,
	// trusting the evidence same as everywhere else.
	// RE-CORRECTED (2026-10-21): that evidence came from a check that ran
	// one instruction before the pointer store (see video.c, 0x03000AD8).
	// Checked after the store, real == the advanced pointer: entry + 352.
	if (outFinalPtr) { *outFinalPtr = r3ptr + GS_SHADOW_SAMPLES; }
	return true;
}

// reasonOut (optional, pass NULL to skip): why this returned false, for the
// real-jump decline-reason breakdown in gsShadowDump --
// 1=wram bounds, 2=type&0x48, 3=bucket/cache mismatch (would be landmarks=07).
static bool gsComputeEligibility(struct GBA* gba, const uint32_t regs[17], int* reasonOut) {
	uint32_t r4chan = regs[4];
	uint32_t r11fp = regs[11];
	uint32_t r12divfreq = regs[12];
	if (!gba->memory.wram || r4chan < 0x02000000 || r4chan + 64 > 0x02040000) {
		if (reasonOut) { *reasonOut = 1; }
		return false;
	}
	const uint8_t* chan = (const uint8_t*) gba->memory.wram + (r4chan - 0x02000000);
	uint8_t type = chan[1];
	// type&0x40 investigation (see STATUS.md): dump the FULL 64-byte channel
	// struct for the first several real occurrences, to see every field at
	// once instead of just the ones we already guessed matter. Logged
	// per-channel-address so repeated calls for the SAME looping channel
	// show how (or whether) each field actually changes call to call.
	// This whole block is diagnostic-only (slot tracking, a full
	// instruction-stepped gsShadowRun ground-truth replay, and several file
	// writes) -- it used to run unconditionally on every type&0x40 channel
	// REGARDLESS of gsShadowDiagnosticsEnabled, because gsComputeEligibility
	// itself is called unconditionally by gsTryRealJump (the real jump path)
	// for every single call. That made it a hidden FPS cost in an otherwise
	// "clean" perf-test build (gsHleJumpEnabled/gsHleJumpBlock1Enabled on,
	// gsShadowDiagnosticsEnabled off) -- gated behind the flag now so a
	// clean build really is clean.
#ifdef GS_DIAGNOSTICS
	if (gsShadowDiagnosticsEnabled && (type & 0x40) && gba->memory.iwram) {
		// CONFIRMATION round: track TWO distinct channel addresses (not just
		// one) with a compact one-line-per-sample format (status/env/count
		// only -- the rest of the struct was already confirmed static in the
		// first pass) so many more consecutive samples fit in the log
		// budget, enough to see at least 2 full wrap cycles per channel and
		// check whether the wrap-to value (0xF0000000 in the first channel)
		// is a fixed constant or varies per instrument/track.
		// Bumped from 2 to 8 slots for the Block2/Block3 synth-model
		// investigation: the first 2 unique type&0x40 channels seen all
		// session turned out to always be ipByte==0 (Block1) -- need more
		// distinct channels/instruments tracked for a real chance of also
		// catching ipByte==1 (Block2) or >=2 (Block3) ones.
#define GS_LOOPCHAN_SLOTS 8
		static uint32_t gsLoopChanLockedAddr[GS_LOOPCHAN_SLOTS] = {0};
		static int gsLoopChanDumpCount[GS_LOOPCHAN_SLOTS] = {0};
		int slot = -1;
		int si0;
		for (si0 = 0; si0 < GS_LOOPCHAN_SLOTS; ++si0) {
			if (r4chan == gsLoopChanLockedAddr[si0]) {
				slot = si0;
				break;
			}
		}
		if (slot < 0) {
			for (si0 = 0; si0 < GS_LOOPCHAN_SLOTS; ++si0) {
				if (gsLoopChanLockedAddr[si0] == 0) {
					gsLoopChanLockedAddr[si0] = r4chan;
					slot = si0;
					if (si0 == 0) {
						// Lock the write-watch (see GBAStore32/gsChanFieldWrite)
						// onto the very first type&0x40 channel seen this
						// session, to find out what (besides the ARM mixer
						// routine itself) touches its count/fw fields --
						// see gsJumpValidationPrepareBlock1/CheckBlock1's
						// investigation into the non-mixer, vblank-rate-shaped
						// count decrement.
						extern uint32_t gsWatchChanAddr;
						gsWatchChanAddr = r4chan;
					}
					break;
				}
			}
		}
		if (slot >= 0 && gsLoopChanDumpCount[slot] < 30) {
			++gsLoopChanDumpCount[slot];
			uint32_t countField, fwField, ptrField;
			memcpy(&countField, chan + 0x18, 4);
			memcpy(&fwField, chan + 0x1C, 4);
			memcpy(&ptrField, chan + 0x28, 4);
			gsShadowLogf("type40[%d] #%d addr=%X status=%02X env=%02X count=%08X fw=%08X ptr=%08X", slot,
				gsLoopChanDumpCount[slot], r4chan, chan[0], chan[9], countField, fwField, ptrField);
			// Why does gsShadowRun never see these channels (0 type40RUN/
			// type40ESCAPE hits despite type48 dominating real-jump
			// declines)? gsShadowPredict's own pre-check skips the call
			// (without even reaching gsShadowRun) whenever r2==0 or
			// r8!=GS_SHADOW_SAMPLES(352) -- log those two specific entry
			// registers here to see if that's the reason.
			gsShadowLogf("type40[%d] #%d regs: r2=%X r8=%X", slot, gsLoopChanDumpCount[slot], regs[2], regs[8]);
			// gsShadowPredict's own GS_SHADOW_MAX budget was getting
			// exhausted by other (far more frequent) channel calls before
			// ever reaching one of these -- call gsShadowRun DIRECTLY here,
			// completely bypassing that budget, so we always get real
			// ground-truth data for type40 channels specifically.
			if (regs[2] != 0 && regs[8] == GS_SHADOW_SAMPLES) {
				int32_t t40predicted[GS_SHADOW_SAMPLES];
				int t40steps = 0;
				uint32_t t40checkpoint[6] = {0, 0, 0, 0, 0, 0};
				bool t40ok = gsShadowRun(gba, regs, t40predicted, NULL, NULL, &t40steps, t40checkpoint, 999);
				gsShadowLogf("type40[%d] #%d gsShadowRun: ok=%d steps=%d landmarks=%02X", slot,
					gsLoopChanDumpCount[slot], t40ok, t40steps, t40checkpoint[0]);
				// SHADOW-ONLY: try the new Block1 (ip==0) synth model against
				// this same ground-truth replay. Never wired to anything
				// real -- gsSynthBlock1Predict is only ever called here.
				if (t40ok) {
					int32_t block1Predicted[GS_SHADOW_SAMPLES];
					int block1Reason = 0;
					bool block1Ok = gsSynthBlock1Predict(gba, regs, block1Predicted, &block1Reason, NULL, NULL, NULL,
						NULL, NULL);
					if (block1Ok) {
						++gsSynthBlock1Attempts;
						if (memcmp(t40predicted, block1Predicted, sizeof(t40predicted)) == 0) {
							++gsSynthBlock1Match;
						} else {
							++gsSynthBlock1Mismatch;
							// Direct file write (bypasses the contended
							// shared text-log buffer, which filled with
							// unrelated entries before these lines got a
							// turn in every prior attempt this session).
							if (gsSynthBlock1Mismatch <= 15) {
								int firstDiff = -1;
								int si;
								for (si = 0; si < GS_SHADOW_SAMPLES; ++si) {
									if (t40predicted[si] != block1Predicted[si]) {
										firstDiff = si;
										break;
									}
								}
								FILE* bf = fopen("sdmc:/3ds/mgba/synth_block1_mismatch.log", "a");
								if (bf) {
									fprintf(bf, "MISMATCH #%d addr=%X firstDiff=%d\n", gsSynthBlock1Mismatch, r4chan,
										firstDiff);
									int lo = firstDiff - 2 < 0 ? 0 : firstDiff - 2;
									int hi = firstDiff + 3 > GS_SHADOW_SAMPLES ? GS_SHADOW_SAMPLES : firstDiff + 3;
									int k;
									for (k = lo; k < hi; ++k) {
										fprintf(bf, "  [%d] shadow=%d block1=%d\n", k, t40predicted[k],
											block1Predicted[k]);
									}
									uint32_t fwField, freqField, ptrField;
									memcpy(&fwField, chan + 0x1C, 4);
									memcpy(&freqField, chan + 0x20, 4);
									memcpy(&ptrField, chan + 0x28, 4);
									fprintf(bf,
										"  r2count=%X r3ptr=%X r4chan=%X r5mix=%X r8=%X r11fp=%X r12=%X fw=%X "
										"freq=%X\n",
										regs[2], regs[3], regs[4], regs[5], regs[8], regs[11], regs[12], fwField,
										freqField);
									if (regs[3] + 6 <= 0x08000000 + gba->memory.romSize) {
										const uint8_t* romBytes =
											(const uint8_t*) gba->memory.rom + (regs[3] - 0x08000000);
										fprintf(bf, "  romBytes CP+0..5 = %02X %02X %02X %02X %02X %02X\n",
											romBytes[0], romBytes[1], romBytes[2], romBytes[3], romBytes[4],
											romBytes[5]);
									}
									fclose(bf);
								}
							}
						}
					} else {
						++gsSynthBlock1Declined[block1Reason < 5 ? block1Reason : 0];
						// Audio-quality investigation ("sounds bad with many
						// simultaneous channels" user report): reason==3 means
						// ipByte!=0, i.e. a REAL Block2/Block3 channel -- never
						// actually seen until very recently (gsTryRealJumpBlock1
						// started showing <100% success for the first time this
						// session). Dump everything we can about it directly
						// (bypassing the shared log buffer) to find out what
						// instrument/sound this actually is.
						if (block1Reason == 3) {
							FILE* b3 = fopen("sdmc:/3ds/mgba/block23_found.log", "a");
							if (b3) {
								uint32_t fwField, freqField, ptrField, countField;
								memcpy(&countField, chan + 0x18, 4);
								memcpy(&fwField, chan + 0x1C, 4);
								memcpy(&freqField, chan + 0x20, 4);
								memcpy(&ptrField, chan + 0x28, 4);
								fprintf(b3,
									"addr=%X status=%02X type=%02X env=%02X count=%08X fw=%08X freq=%08X ptr=%08X "
									"r2=%X r3=%X\n",
									r4chan, chan[0], chan[1], chan[9], countField, fwField, freqField, ptrField,
									regs[2], regs[3]);
								if (gba->memory.rom && regs[3] + 8 <= 0x08000000 + gba->memory.romSize &&
									regs[3] >= 0x08000000) {
									const uint8_t* romBytes = (const uint8_t*) gba->memory.rom + (regs[3] - 0x08000000);
									fprintf(b3, "  romBytes CP+0..7 = %02X %02X %02X %02X %02X %02X %02X %02X\n",
										romBytes[0], romBytes[1], romBytes[2], romBytes[3], romBytes[4], romBytes[5],
										romBytes[6], romBytes[7]);
								}
								fclose(b3);
							}
						}
					}
					// SHADOW-ONLY: same comparison for the Block2 (ipByte==1)
					// model. Never wired to anything real.
					int32_t block2Predicted[GS_SHADOW_SAMPLES];
					int block2Reason = 0;
					bool block2Ok = gsSynthBlock2Predict(gba, regs, block2Predicted, &block2Reason);
					if (block2Ok) {
						++gsSynthBlock2Attempts;
						if (memcmp(t40predicted, block2Predicted, sizeof(t40predicted)) == 0) {
							++gsSynthBlock2Match;
						} else {
							++gsSynthBlock2Mismatch;
							if (gsSynthBlock2Mismatch <= 15) {
								int firstDiff2 = -1;
								int si2;
								for (si2 = 0; si2 < GS_SHADOW_SAMPLES; ++si2) {
									if (t40predicted[si2] != block2Predicted[si2]) {
										firstDiff2 = si2;
										break;
									}
								}
								FILE* bf2 = fopen("sdmc:/3ds/mgba/synth_block2_mismatch.log", "a");
								if (bf2) {
									fprintf(bf2, "MISMATCH #%d addr=%X firstDiff=%d\n", gsSynthBlock2Mismatch, r4chan,
										firstDiff2);
									int lo2 = firstDiff2 - 2 < 0 ? 0 : firstDiff2 - 2;
									int hi2 = firstDiff2 + 3 > GS_SHADOW_SAMPLES ? GS_SHADOW_SAMPLES : firstDiff2 + 3;
									int k2;
									for (k2 = lo2; k2 < hi2; ++k2) {
										fprintf(bf2, "  [%d] shadow=%d block2=%d\n", k2, t40predicted[k2],
											block2Predicted[k2]);
									}
									uint32_t fwField2, freqField2;
									memcpy(&fwField2, chan + 0x1C, 4);
									memcpy(&freqField2, chan + 0x20, 4);
									fprintf(bf2,
										"  r2count=%X r3ptr=%X r4chan=%X r5mix=%X r8=%X r11fp=%X r12=%X fw=%X "
										"freq=%X\n",
										regs[2], regs[3], regs[4], regs[5], regs[8], regs[11], regs[12], fwField2,
										freqField2);
									if (regs[3] + 2 <= 0x08000000 + gba->memory.romSize) {
										const uint8_t* romBytes2 =
											(const uint8_t*) gba->memory.rom + (regs[3] - 0x08000000);
										fprintf(bf2, "  romBytes CP+0..1 = %02X %02X\n", romBytes2[0], romBytes2[1]);
									}
									fclose(bf2);
								}
							}
						}
					} else {
						++gsSynthBlock2Declined[block2Reason < 5 ? block2Reason : 0];
					}
				}
			}
		}
	}
#endif // GS_DIAGNOSTICS
	// Found via full-session jump-validation mismatches: channels with
	// type&0x40 set (looping samples -- background music channels
	// specifically, which is almost certainly why a loop-enabled battle
	// music channel ended up producing wrong, jarring audio once the real
	// jump was briefly tested) don't use the 0x18 struct field as a simple
	// decrementing sample count at all -- real-hardware values observed
	// there were round numbers like 0xE0000000/0xD0000000/0xC0000000,
	// clearly something else entirely (likely loop-point/wrap bookkeeping),
	// not modeled here. Mirrors the existing type&0x08 (TONEDATA_TYPE_FIX)
	// exclusion in gsFastPredict -- not previously checked here at all,
	// which is exactly the gap that let the real jump touch this channel
	// type despite gsFastPredict itself correctly declining other paths.
	if (type & 0x48) {
		if (reasonOut) { *reasonOut = 2; }
		// Investigated and ruled out (shadow-only, real behavior here never
		// changed from unconditionally declining type&0x40): hypothesized
		// that these channels only branch away to the unmodeled 0x3000c8c
		// routine when regs[2] (mirrors the channel's own "count" field,
		// chan+0x18) is exactly 0, based on one real trace that fell through
		// to the main loop. A broader shadow-validated sample (gsShadowRun
		// ground truth vs gsFastPredict's landmarks=05 prediction, 2000
		// attempts) refuted it: the two channels sampled took the 0x3000c8c
		// branch (landmarks=00, i.e. no main-loop landmark ever hit) on
		// every count value observed (0xB0000000-0xF0000000, all nonzero),
		// so whatever actually gates that branch isn't simply count==0.
		// Properly answering this needs the 0x3000c8c routine itself
		// reverse-engineered (see dumps/full_disasm.txt 0x3000c8c-0x3000df4),
		// not a shortcut on the existing exclusion.
		return false;
	}
	uint32_t frequency;
	memcpy(&frequency, chan + 0x20, 4);
	uint32_t step = r12divfreq * frequency;

	bool pl1 = ((int32_t) (step - 0x800000u)) >= 0;
	uint32_t r0;
	if (!pl1) {
		r0 = 0x30008D4u;
	} else {
		bool pl2 = ((int32_t) (step - 0x1000000u)) >= 0;
		r0 = pl2 ? 0x3000904u : 0x30008ECu;
	}
	(void) r11fp; // fp's own possible <<1 here doesn't affect this eligibility check itself

	if (!gba->memory.iwram) {
		if (reasonOut) { *reasonOut = 1; }
		return false;
	}
	uint32_t cached;
	memcpy(&cached, (const uint8_t*) gba->memory.iwram + 0x8D0, 4);
	bool eligible = r0 == cached;
	if (!eligible && reasonOut) { *reasonOut = 3; }
	return eligible;
}

// reasonOut (optional, pass NULL to skip): why this returned false --
// 1=count0/r8n!=352, 2=wram bounds, 3=type&0x08, 4=rom bounds(entry),
// 5=early-exit path (r2count<=r0v), 6=iwram bounds, 7=mid-loop rom bounds.
// allowEarlyExit (2026-10-17, see STATUS.md "early-exit path" investigation):
// when true, skips the `r2count<=r0v` exclusion (reasonOut=5) entirely.
// Confirmed via direct ground-truth capture (gsShadowRun, raised
// GS_MAX_STEPS) across 2 independent real early-exit/loop-restart calls:
// this exact formula, completely unmodified, matches the real accumulator
// bit-for-bit (clean integer `contribution/fp` every single sample, 0 to
// 351, both calls) even though entryCount was far smaller than 352 -- i.e.
// the exclusion was overly conservative for at least this common case, the
// mixer math itself needs no special handling. All EXISTING call sites pass
// false, preserving their exact prior behavior; only the new early-exit
// real-jump path passes true.
static bool gsFastPredict(struct GBA* gba, const uint32_t regs[17], int32_t outAccum[GS_SHADOW_SAMPLES],
	uint32_t landmarks, uint32_t* outFinalPhase, uint32_t* outFinalRomPos, int* reasonOut, bool allowEarlyExit) {
	uint32_t r2count = regs[2];
	uint32_t r3ptr = regs[3];
	uint32_t r4chan = regs[4];
	uint32_t r5mix = regs[5];
	uint32_t r8n = regs[8];
	uint32_t r11fp = regs[11];
	uint32_t r12divfreq = regs[12];

	if (r2count == 0 || r8n != GS_SHADOW_SAMPLES) {
		if (reasonOut) { *reasonOut = 1; }
		return false;
	}
	if (!gba->memory.wram || r4chan < 0x02000000 || r4chan + 64 > 0x02040000) {
		if (reasonOut) { *reasonOut = 2; }
		return false;
	}
	const uint8_t* chan = (const uint8_t*) gba->memory.wram + (r4chan - 0x02000000);
	uint8_t type = chan[1];
	if (type & 0x08) { // TONEDATA_TYPE_FIX -- different code path, not modeled here
		if (reasonOut) { *reasonOut = 3; }
		return false;
	}

	uint32_t fw, frequency;
	memcpy(&fw, chan + 0x1C, 4);
	memcpy(&frequency, chan + 0x20, 4);
	uint32_t step = r12divfreq * frequency;
	// Hallazgo empirico (comparando contra r4 real, leido directo de la CPU
	// con un diagnostico puntual en gsShadowRun, en dos canales con el bit23
	// del producto en estados OPUESTOS): el "step" real, TAL COMO SE USA
	// DENTRO DEL LOOP (en "adds r7,r7,r4"), SIEMPRE tiene los bits 23-31
	// ENCENDIDOS sobre la simple multiplicacion r12divfreq*frequency -- un
	// OR con 0xFF800000, NO una suma (una suma solo coincide cuando el
	// bit23 del producto ya es 0; cuando el bit23 ya es 1, sumar genera un
	// acarreo que el hardware real NO tiene, asi que el OR es el que
	// reproduce ambos casos exacto). Esto hace que "fw + step" tenga el
	// signo correcto (bit31) tanto cuando da "pl" como cuando da "mi" --
	// antes de este ajuste, el signo salia mal cada vez que el producto
	// limpio ya superaba 0x7FFFFF, llevando a tomar la rama de
	// avance/fetch equivocada. El patron de bits (0xFF800000) coincide con
	// la mascara que se usa despues en el loop (`phase &= ~0xFF800000`),
	// sugiriendo que es intencional (el step real ya viene "pre-marcado"
	// para ese esquema), aunque no hemos rastreado la instruccion exacta,
	// mas arriba en el codigo (antes de la entrada 0x3000728), que lo
	// origina. IMPORTANTE: este ajuste solo se aplica al step que avanza
	// la fase DENTRO del loop; el chequeo de elegibilidad de mas abajo
	// (r2count<=r0v, que imita "umlal r1,r0,r4,r8" antes de entrar al loop)
	// usa el step SIN este ajuste -- aplicarlo ahi tambien hacia que
	// canales validos (que SI terminan el loop en hardware real) fueran
	// descartados de mas, probablemente porque ese chequeo usa un r8
	// distinto al definitivo (352) en ese punto del codigo real, algo que
	// todavia no hemos rastreado.
	uint32_t loopStep = step | 0xFF800000u;
#ifdef GS_DIAGNOSTICS
	if (gsFastDebugWanted) {
		gsShadowLogf("  chanread: r4chan=%X fw=%08X frequency=%08X r12divfreq=%X step=%08X loopStep=%08X", r4chan,
			fw, frequency, r12divfreq, step, loopStep);
		uint32_t statusFlags = chan[0];
		uint32_t typeByte = chan[1];
		uint32_t countField;
		memcpy(&countField, chan + 0x18, 4);
		gsShadowLogf("  chanread2: statusFlags=%X type=%X count=%08X", statusFlags, typeByte, countField);
	}
#endif

	if (!gba->memory.rom || r3ptr < 0x08000000 || r3ptr + 2 > 0x08000000 + gba->memory.romSize) {
		if (reasonOut) { *reasonOut = 4; }
		return false;
	}
	const int8_t* rom = (const int8_t*) gba->memory.rom;
	int32_t curSample = rom[r3ptr - 0x08000000];
	int32_t nextSample = rom[r3ptr - 0x08000000 + 1];
	uint32_t romPos = r3ptr + 1;
#ifdef GS_DIAGNOSTICS
	if (gsFastDebugWanted) {
		gsShadowLogf("  romread: r3ptr=%X curSample=%d nextSample=%d romSize=%X", r3ptr, curSample, nextSample,
			(unsigned) gba->memory.romSize);
	}
#endif

	uint32_t carry = r11fp & 1;
	uint32_t fp = ((r11fp >> 1) + 0x8000 + carry) & ~(uint32_t) 0xFF00;

	uint64_t prod = (uint64_t) step * (uint64_t) r8n + (uint64_t) fw;
	uint32_t lo = (uint32_t) prod;
	uint32_t hi = (uint32_t) (prod >> 32);
	uint32_t r1v = lo >> 23;
	uint32_t r0v = r1v | (hi << 9);
	if (r2count <= r0v && !allowEarlyExit) {
		if (reasonOut) { *reasonOut = 5; }
		// Cheap, uncapped live tally (2026-10-18): splits the early-exit
		// reason by whether it's the r2count==0 "idle"-looking sub-case or
		// the genuine partial-count one, to measure how OFTEN the zero-count
		// case actually happens in real play before investing in reverse-
		// engineering it (ltrace captures from 2026-10-17 showed it's NOT
		// actually idle/silent -- landmarksHit=00, a structurally different
		// code path from everything else modeled so far, with a non-trivial
		// real step count -- so whether it's worth the effort hinges on
		// frequency, which this counter answers).
		if (r2count == 0) {
			++gsEarlyExitZeroLiveCount;
		} else {
			++gsEarlyExitPartialLiveCount;
		}
		return false;
	}

	if (!gba->memory.iwram || r5mix < 0x03000000 || r5mix + GS_SHADOW_SAMPLES * 4 > 0x03008000) {
		if (reasonOut) { *reasonOut = 6; }
		return false;
	}

	// Found via a real mismatch (landmarks=07, the "cache recompute" path):
	// that path reloads r0/r1/r2/r6/r9/sl from a resampling cache/
	// coefficient table in IWRAM before entering the main loop, instead of
	// r6/r9 coming from the straightforward "read curSample from ROM" this
	// port assumes unconditionally. Confirmed from a real mismatch: `fresh`
	// stayed frozen at the same value across two samples while real
	// hardware's actual per-sample contribution clearly changed, consistent
	// with the real r6/r9 not coming from our assumed ROM-read path at all
	// in that case. (First attempt tried to detect this by reading the
	// real routine's own cache-check value straight from IWRAM at a fixed
	// address, 0x030008D0 -- wrong, that turned out to not be `r0v` at all,
	// it's a resampling-table address computed completely differently, so
	// comparing it against our own r0v never matched and skipped 100% of
	// calls. Using the already-computed landmarks bitmask from gsShadowRun
	// instead is simpler and provably correct, since it's the real
	// interpreter's own record of which addresses actually got hit.) Only
	// proceed for the one landmark pattern extensively validated as safe
	// (0x05: the common "no cache recompute, no loop-restart" case).
	//
	// EXPERIMENT (shadow-only -- see STATUS.md): also attempt 0x07 here.
	// Disassembly shows 0x07's "cache recompute" block (0x30007f0-0x3000818)
	// is actually self-modifying code: it copies one of 3 fixed sets of
	// pre-built instructions (at 0x30008D4/0x30008EC/0x3000904, one per
	// pitch bucket) into the main loop body at 0x3000820 itself, then falls
	// through into it. That's a plausible reason landmarks=05 already
	// predicts correctly regardless of which bucket is active: if the 3
	// variants are just differently-scheduled instructions computing the
	// SAME math (not different results), gsFastPredict's math-level model
	// should be equally valid right after a 0x07 rewrite too. This flag
	// ONLY affects the FAST PORT vs armTable shadow comparison below (which
	// passes the real observed landmarks value) -- gsTryRealJump and
	// gsJumpValidationPrepare both always pass a hardcoded literal 0x05, so
	// they're completely unaffected by this and stay exactly as safe as
	// before. Never wire 0x07 into the real jump until this shows clean
	// across an extended varied session, same as 0x05 was before it.
	if (landmarks != 0x05 && landmarks != 0x07) {
		if (reasonOut) { *reasonOut = 8; }
		return false;
	}
	// landmarks=07 EXPERIMENT continued: decoded the actual self-modified
	// instructions at 0x3000828-0x3000840 directly from a real-hardware
	// register sweep (see STATUS.md) -- the medium/high bucket's per-sample
	// sequence is structurally different from the low bucket's, not just a
	// shift-amount tweak (unconditional ROM advance + a second fetch).
	//
	// CRITICAL: this must ONLY ever branch on the bucket when landmarks is
	// ACTUALLY 0x07 (a real cache-recompute call). gsTryRealJump and
	// gsJumpValidationPrepare both call this with a hardcoded literal 0x05
	// (see their own comments) regardless of which bucket the channel is
	// really in -- a FIRST version of this gated purely on the channel's
	// own step/frequency, with no landmarks check at all, which meant the
	// still-unvalidated medium/high formula silently started computing
	// REAL audio output for any real-jumped channel that happened to land
	// in that bucket. That produced audible stutter/distortion on real
	// hardware (reported directly) despite this whole feature supposedly
	// being shadow-only. Gating on `landmarks == 0x07` specifically (not
	// just the bucket) keeps every landmarks==0x05 call -- real jump
	// included -- on the single long-validated low-bucket formula, exactly
	// as it always was before this experiment started.
	bool gsMediumOrHighBucket = landmarks == 0x07 && ((int32_t) (step - 0x800000u)) >= 0;
	int32_t acc[GS_SHADOW_SAMPLES];
	memcpy(acc, (const uint8_t*) gba->memory.iwram + (r5mix - 0x03000000), sizeof(acc));

	uint32_t phase = fw;
	int32_t curByte = curSample;
	int32_t delta = nextSample - curSample;
	// Disassembly of the real unrolled loop (0x3000824-0x30008b4) shows the
	// product step is `mul` (unconditional) only on the FIRST sample of
	// each group of 4 (right after the outer loop's `ldm`); the other three
	// use `mulne`, conditional on whatever flags are currently live. When
	// that condition is false, the multiply is skipped entirely and r9
	// keeps whatever it was left as by the PREVIOUS sample's own
	// `asr #22` + `adds r9,r9,r6,lsl#1` -- i.e. the fully-processed r9 from
	// last sample, not the raw product -- and THIS sample's asr/adds (which
	// always run, unconditionally) reprocess that stale value again. An
	// earlier attempt wrongly modeled this as the *accumulate* (`mlane`)
	// being skipped based on delta==0, which is value-transparent anyway
	// (skipping `acc += fp*0` changes nothing) and was reverted. The real
	// gating condition traces back to: if the previous sample fetched a new
	// ROM byte (`pl` true), the flags come from `subspl ip,ip,r6` (i.e.
	// newDelta == 0); otherwise they come from `adds r7,r7,r4` itself (i.e.
	// the raw, pre-mask phase sum == 0, which is essentially never true).
	int32_t r9reg = 0;
	bool nextFresh = true;

#ifdef GS_DIAGNOSTICS
	if (gsFastDebugWanted) {
		gsFastDebugFp = fp;
		gsFastDebugBucket = gsMediumOrHighBucket;
	}
#endif
	int i;
	if (gsMediumOrHighBucket) {
		// MEDIUM/HIGH bucket per-sample algorithm -- decoded directly from
		// the real self-modified instructions at 0x3000828-0x3000840,
		// captured via a register sweep on real hardware (not inferred from
		// a static dump, not back-calculated from accumulator deltas --
		// both of those were tried and proved unreliable, see STATUS.md).
		// Structurally different from the low bucket, not just a
		// shift-amount tweak:
		//   ADDS r9, r6, r9, ASR #23  -- r9 = curByte(OLD) + (r9(OLD) >> 23)
		//   ADD  r6, ip, r6            -- curByte += delta, UNCONDITIONALLY every sample
		// THIRD pass -- this time from a REAL objdump disassembly of the
		// actual patched bytes (dumped to selfmod_dump.bin and disassembled
		// properly), not hand-decoded opcodes or back-calculated guesses.
		// The verified instruction sequence per sample (0x3000824-0x3000844,
		// repeating every 0x24 bytes for the 4 unrolled positions):
		//   mul/mulne r9, r7, ip        -- fresh product (unconditional only
		//                                  for position 0 of each group of
		//                                  4; mulne elsewhere, same
		//                                  conditional-skip pattern as the
		//                                  low bucket)
		//   adds r9, r6, r9, asr #23    -- ALWAYS runs: r9 = curByte(OLD) + (r9>>23)
		//   add  r6, ip, r6             -- ALWAYS runs: curByte += delta (unconditional, unlike low bucket's curByte update which is pl-gated)
		//   mlane r0/r1/sl/lr, fp, r9, r0/r1/sl/lr -- acc[pos] += fp*r9 (one
		//                                  of 4 DIFFERENT accumulator
		//                                  registers per position, loaded/
		//                                  stored as a group of 4 -- still
		//                                  maps onto sequential acc[i]
		//                                  memory words, modeled
		//                                  unconditionally like the low
		//                                  bucket already does)
		//   adds r7, r7, r4             -- phase advance, sets flags for pl
		//   ldrsbpl r6, [r3,#1]!        -- if pl: curByte = fresh ROM byte (overwrites the unconditional add above), r3+=1
		//   ldrsb   ip, [r3,#1]!        -- UNCONDITIONALLY fetch ANOTHER byte, r3+=1 again
		//   subs ip, ip, r6             -- delta = that second fetch - curByte; sets flags for the NEXT position's mulne (unconditional subs, unlike low bucket's pl-gated subspl)
		//   bic r7, r7, r2, asr #1      -- same 0xFF800000 phase mask as the low bucket, different encoding
		// Net: curByte/romPos advance EVERY sample (not just on pl), and the
		// freshness flag for the NEXT sample comes from this unconditional
		// subs every time (simpler than the low bucket's pl-dependent
		// flag source).
		for (i = 0; i < GS_SHADOW_SAMPLES; ++i) {
			bool freshThisSample = (i % 4 == 0) ? true : nextFresh;
			if (freshThisSample) {
				r9reg = (int32_t) ((uint32_t) phase * (uint32_t) delta);
			}
			// The verified disassembly literally reads "adds r9,r6,r9,asr#23"
			// (shift by 23, r6/curByte NOT doubled) -- but precise 64-bit
			// arithmetic on real data (phase=0x64DFA0, delta=-7, curByte=24,
			// real r9reg=36) gives EXACTLY 18 with that literal reading
			// (exactly half of 36), while the LOW bucket's shift22+double
			// gives EXACTLY 36. Since r6 here is set by earlier (unpatched,
			// not captured in our dump) setup code we haven't seen, the
			// simplest explanation is r6 already holds a pre-doubled value
			// by the time this runs, making the net math identical to the
			// low bucket despite the different instruction encoding -- so
			// use the verified-correct NET result (shift22+double) for the
			// FRESH case. For the non-fresh (reprocessing) case, a 9-sample
			// real dump (curByte=-1, delta=0) showed real r9reg alternating
			// -2 (fresh) / -4 (non-fresh) every sample -- but shift22+double
			// applied to the ALREADY-small fresh result (-2) saturates to
			// -1>>22=-1, giving -1+-2=-3, not -4. Applying NO shift at all
			// (-2 unshifted) + curByte*2(-2) = -4 matches exactly. So: shift
			// only applies when computing fresh from the raw phase*delta
			// product; reprocessing an already-computed r9 does not reshift
			// it again, just re-adds curByte*2.
			if (freshThisSample) {
				r9reg = r9reg >> 22;
			}
			r9reg = (int32_t) ((uint32_t) r9reg + ((uint32_t) curByte << 1));
#ifdef GS_DIAGNOSTICS
			if (gsFastDebugWanted) {
				gsFastDebugFreshR9[i] = (uint32_t) r9reg;
				gsFastDebugStaleR9[i] = freshThisSample ? 0 : 1;
				gsFastDebugCurByte[i] = curByte;
			}
#endif
			acc[i] = (int32_t) ((uint32_t) acc[i] + (uint32_t) fp * (uint32_t) r9reg);
			curByte = curByte + delta; // unconditional, always

#ifdef GS_DIAGNOSTICS
			if (gsFastDebugWanted && i < 5) {
				gsShadowLogf("  i=%d phase_before=%08X loopStep=%08X", i, phase, loopStep);
			}
#endif
			uint32_t newPhase = phase + loopStep;
			bool pl = ((int32_t) newPhase) >= 0;
			phase = newPhase;
#ifdef GS_DIAGNOSTICS
			if (gsFastDebugWanted) {
				gsFastDebugPl[i] = pl;
				if (i < 5) {
					gsShadowLogf("  i=%d newPhase=%08X pl=%d", i, newPhase, pl);
				}
			}
#endif
			if (pl) {
				romPos += 1;
				if (romPos < 0x08000000 || romPos + 1 > 0x08000000 + gba->memory.romSize) {
					if (reasonOut) { *reasonOut = 7; }
					return false;
				}
				curByte = rom[romPos - 0x08000000];
			}
			romPos += 1;
			if (romPos < 0x08000000 || romPos + 1 > 0x08000000 + gba->memory.romSize) {
				if (reasonOut) { *reasonOut = 7; }
				return false;
			}
			int32_t freshlyFetched = rom[romPos - 0x08000000];
			delta = freshlyFetched - curByte;
			nextFresh = (delta != 0); // from the unconditional `subs ip,ip,r6`
#ifdef GS_DIAGNOSTICS
			if (gsFastDebugWanted) {
				gsFastDebugDelta[i] = delta;
			}
#endif
			phase = phase & ~0xFF800000u;
		}
	} else {
	for (i = 0; i < GS_SHADOW_SAMPLES; ++i) {
		bool freshThisSample = (i % 4 == 0) ? true : nextFresh;
		if (freshThisSample) {
			r9reg = (int32_t) ((uint32_t) phase * (uint32_t) delta);
		}
		r9reg = r9reg >> 22; // always runs (`asr`), even when the multiply above was skipped
		r9reg = (int32_t) ((uint32_t) r9reg + ((uint32_t) curByte << 1)); // left-shifting a possibly-negative
			// int32_t directly is undefined behavior in C (ARM's LSL doesn't care about sign) -- shift the
			// unsigned bit pattern instead, matching what the real barrel shifter actually does
#ifdef GS_DIAGNOSTICS
		if (gsFastDebugWanted) {
			gsFastDebugFreshR9[i] = (uint32_t) r9reg;
			gsFastDebugStaleR9[i] = freshThisSample ? 0 : 1;
			gsFastDebugCurByte[i] = curByte;
		}
#endif
		acc[i] = (int32_t) ((uint32_t) acc[i] + (uint32_t) fp * (uint32_t) r9reg);

#ifdef GS_DIAGNOSTICS
		if (gsFastDebugWanted && i < 5) {
			gsShadowLogf("  i=%d phase_before=%08X loopStep=%08X", i, phase, loopStep);
		}
#endif
		uint32_t newPhase = phase + loopStep;
		bool pl = ((int32_t) newPhase) >= 0;
		phase = newPhase;
#ifdef GS_DIAGNOSTICS
		if (gsFastDebugWanted) {
			gsFastDebugPl[i] = pl;
			if (i < 5) {
				gsShadowLogf("  i=%d newPhase=%08X pl=%d", i, newPhase, pl);
			}
		}
#endif
		if (pl) {
			curByte = curByte + delta;
			// `ldrsbpl ip,[r3,#1]!` is PRE-indexed: it advances r3 by 1
			// FIRST, then reads from the NEW address. Previously this read
			// at the OLD romPos then incremented after (post-index),
			// which re-read the same byte already consumed as
			// `nextSample`/the previous fetch instead of the next new one.
			romPos += 1;
			if (romPos < 0x08000000 || romPos + 1 > 0x08000000 + gba->memory.romSize) {
				if (reasonOut) { *reasonOut = 7; }
				return false;
			}
			int8_t rawNext = rom[romPos - 0x08000000];
			delta = (int32_t) rawNext - curByte;
			nextFresh = (delta != 0); // flags come from `subspl ip,ip,r6` == newDelta
		} else {
			nextFresh = (newPhase != 0); // flags still come from `adds r7,r7,r4` -- virtually always true
		}
#ifdef GS_DIAGNOSTICS
		if (gsFastDebugWanted) {
			gsFastDebugDelta[i] = delta;
		}
#endif
		phase = phase & ~0xFF800000u;
	}
	}

	memcpy(outAccum, acc, sizeof(acc));
	// For the real HLE jump (see gsTryRealJump): these are exactly the
	// values the real routine itself writes back to the channel struct on
	// normal exit (`fw` at offset 0x1C, `currentPointer` at offset 0x28 --
	// the real code does `sub r3,r3,#1` right before storing it, see
	// STATUS.md's "currentPointer written back is r3-1" note).
	if (outFinalPhase) {
		*outFinalPhase = phase;
	}
	if (outFinalRomPos) {
		*outFinalRomPos = romPos - 1;
	}
	return true;
}

// RE-ENABLED for a second real audible test after root-causing the
// previous failure: the first attempt caught a real gap (GS_SHADOW_MAX
// capped validation to the first 64 calls while the jump itself ran
// unboundedly) plus two real formula bugs (type&0x48 loop/background-music
// channels, and the pitch-bucket-dependent extra -352 on count, previously
// misattributed to status&0x10). Full-session validation (unconditional,
// not capped) now shows matched=90597 mismatched=0 after fixing those --
// see STATUS.md. gsTryRealJump was kept in sync with the same fixes. Revert
// to false immediately if anything sounds wrong again.
bool gsHleJumpEnabled = GS_HLE_JUMP_DEFAULT && ((GS_HLE_PATH_MASK >> 0) & 1);
static int gsHleJumpAttemptCount = 0;
static int gsHleJumpSuccessCount = 0;

// The real jump: when enabled AND gsComputeEligibility AND gsFastPredict
// both succeed, this makes the fast port's result *actually* the game's
// audio -- the one function in this file that writes real IWRAM and
// redirects the real CPU, instead of only predicting/comparing.
//
// What it does, mirroring exactly what the real interpreted routine would
// have done for this one call (see STATUS.md's "Investigated: what it
// actually takes to do the real HLE jump" and "Eligibility pre-check"
// entries for how each piece here was derived from the real disassembly):
//   1. gsComputeEligibility: would the real routine take the direct,
//      no-recompute path (landmarks=05)? If not, bail -- let the
//      interpreter run this call normally, exactly like it always has.
//   2. gsFastPredict: compute the 352-sample mix result the same way
//      already cross-validated bit-exact against the real interpreter.
//      If it declines (any of its own eligibility gates), bail.
//   3. Write that result to the real mix accumulator in IWRAM (the normal
//      interpreted path would have produced the identical bytes there).
//   4. Patch the 3 channel struct fields the real exit path writes back:
//      fw (0x1C), count unchanged (0x18), currentPointer-1 (0x28).
//   5. Restore r4/r9/ip and sp to their exact values from function entry
//      (undoing the entry `push {r4,r9,ip}` -- we still have those exact
//      values in `regs[]` from the entry snapshot, no stack read needed).
//   6. Point the real CPU at 0x3000ADC in Thumb mode and let the real
//      interpreter take over from there (the per-channel driver loop /
//      downsample routine -- unconditional straight-line code from the
//      mixer's real exit point, so this is the structurally guaranteed
//      landing spot for any call that would have reached 0x3000970).
//
// Returns true if the jump was taken (caller must NOT let the interpreter
// execute this call itself in that case -- the CPU has already been
// redirected past it).
// Decline-reason breakdown for the real jump specifically (see
// gsShadowDump): index 0 = gsComputeEligibility reasons (1=wram bounds,
// 2=type&0x48, 3=bucket/cache mismatch -- i.e. this call would actually be
// landmarks=07); index 1 = gsFastPredict reasons (1=count0/r8n!=352,
// 2=wram bounds, 3=type&0x08, 4=rom bounds entry, 5=early-exit r2count<=r0v,
// 6=iwram bounds, 7=mid-loop rom bounds, 8=landmarks gate -- 8 should never
// happen here since this always passes the literal 0x05). Investigating why
// the real jump only succeeds on ~49% of attempts even though this is
// restricted to the already-100%-validated landmarks=05 path -- is that
// ceiling mostly landmarks=07 (bucket cache misses, reason 3, not fixable
// without finishing that other investigation) or something else entirely
// fixable here.
static int gsEligDeclineReason[4] = {0}; // indices 1,2,3 used
static int gsFPDeclineReason[9] = {0}; // indices 1-8 used

// SHADOW-ONLY (never affects the real jump): for every reason==3 (bucket/
// cache mismatch) decline, run the real ground-truth interpreter just far
// enough to read back its actual landmarks value, to settle the open
// question in the comment above -- is a bucket mismatch ALWAYS the
// unmodeled landmarks=07 recompute path, or does the real routine
// sometimes still take landmarks=05 anyway (meaning our r0==cached gate is
// overly conservative and could be relaxed with zero new modeling work)?
static int gsBucketMissLandmarks05Count = 0; // real routine took 05 anyway -- gate is overly strict
static int gsBucketMissLandmarks07Count = 0; // real routine took 07 -- confirms the unmodeled recompute path
static int gsBucketMissLandmarksOtherCount = 0; // neither -- something else entirely

bool gsTryRealJump(struct GBA* gba, struct ARMCore* cpu, const uint32_t regs[17]) {
	if (!gsHleJumpEnabled) {
		return false;
	}
	++gsHleJumpAttemptCount;
	int eligReason = 0;
	if (!gsComputeEligibility(gba, regs, &eligReason)) {
		if (eligReason >= 0 && eligReason < 4) {
			++gsEligDeclineReason[eligReason];
		}
#ifdef GS_DIAGNOSTICS
		if (eligReason == 3) {
			int32_t gtPredicted[GS_SHADOW_SAMPLES];
			int gtSteps = 0;
			uint32_t gtCheckpoint[6] = {0, 0, 0, 0, 0, 0};
			if (gsShadowRun(gba, regs, gtPredicted, NULL, NULL, &gtSteps, gtCheckpoint, 999)) {
				if (gtCheckpoint[0] == 0x05) {
					++gsBucketMissLandmarks05Count;
				} else if (gtCheckpoint[0] == 0x07) {
					++gsBucketMissLandmarks07Count;
				} else {
					++gsBucketMissLandmarksOtherCount;
				}
			}
		}
#endif
		return false;
	}
	int32_t accResult[GS_SHADOW_SAMPLES];
	uint32_t finalPhase, finalRomPos;
	int fpReason = 0;
	if (!gsFastPredict(gba, regs, accResult, 0x05, &finalPhase, &finalRomPos, &fpReason, false)) {
		if (fpReason >= 0 && fpReason < 9) {
			++gsFPDeclineReason[fpReason];
		}
		return false;
	}

	uint32_t r4chan = regs[4];
	uint32_t r5mix = regs[5];
	uint32_t r2count = regs[2];
	// gsFastPredict already re-validated r4chan/r5mix bounds internally
	// before succeeding, but this function writes real memory, so re-check
	// explicitly here too rather than trusting that internal validation
	// transitively covers this call site.
	if (!gba->memory.wram || r4chan < 0x02000000 || r4chan + 64 > 0x02040000) {
		return false;
	}
	if (!gba->memory.iwram || r5mix < 0x03000000 || r5mix + GS_SHADOW_SAMPLES * 4 > 0x03008000) {
		return false;
	}

	// Step 3: write the mix result.
	memcpy((uint8_t*) gba->memory.iwram + (r5mix - 0x03000000), accResult, sizeof(accResult));

	// Step 4: patch the 3 channel struct fields. Formulas confirmed
	// empirically via gsJumpValidationPrepare/Check (see STATUS.md) --
	// count is NOT unchanged and currentPointer is NOT finalRomPos, despite
	// earlier (wrong) assumptions; keep this in sync with
	// gsJumpValidationPrepare if either formula is revised again.
	uint8_t* chan = (uint8_t*) gba->memory.wram + (r4chan - 0x02000000);
	uint32_t numFetches = finalRomPos - regs[3];
	// Pitch-bucket-based extraDecrement -- see gsJumpValidationPrepare's
	// comment for why this replaced the earlier (wrong) status&0x10 check.
	// Keep in sync with that function if this is revised again.
	// FIX (found via real mismatch data, audio-quality investigation): the
	// high bucket (step >= 0x1000000) was previously "untested... treated
	// as low bucket (no extra)" -- WRONG, and NOT actually shadow-only
	// despite that old comment's claim: this exact formula also lives here,
	// in the function that writes real memory, so every high-bucket channel
	// that took the real jump had its real count field corrupted by -704
	// (2*GS_SHADOW_SAMPLES) too little decrement. 31 real-hardware-pattern
	// mismatches via Azahar (jumpval_mismatch.log) all showed fw/ptr exactly
	// right but count off by precisely 2*352, 100% consistently, for
	// high-frequency channels (freq=0xB53A/0xB58C/0xB682) -- confirms the
	// high bucket needs 2*GS_SHADOW_SAMPLES, not 0.
	uint32_t ownFrequency;
	memcpy(&ownFrequency, chan + 0x20, 4);
	uint32_t ownStep = regs[12] * ownFrequency;
	bool ownPl1 = ((int32_t) (ownStep - 0x800000u)) >= 0;
	bool ownPl2 = ((int32_t) (ownStep - 0x1000000u)) >= 0;
	uint32_t extraDecrement = !ownPl1 ? 0 : (!ownPl2 ? GS_SHADOW_SAMPLES : 2 * GS_SHADOW_SAMPLES);
	uint32_t finalCount = r2count - numFetches - extraDecrement;
	memcpy(chan + 0x1C, &finalPhase, 4);
	memcpy(chan + 0x18, &finalCount, 4);
	// currentPointer advances by exactly what count drops: numFetches plus
	// the same pitch-bucket extraDecrement (the old "entry pointer
	// unchanged" rule came from a check that ran before the store; see
	// video.c, 0x03000AD8). Confirmed 2026-10-21.
	uint32_t finalPtr = finalRomPos + extraDecrement;
	memcpy(chan + 0x28, &finalPtr, 4);

	// Step 5: restore r4/r9/ip/sp to their exact entry-time values.
	cpu->gprs[4] = (int32_t) regs[4];
	cpu->gprs[9] = (int32_t) regs[9];
	cpu->gprs[12] = (int32_t) regs[12];
	cpu->gprs[13] = (int32_t) regs[13];

	// Step 6: jump to the real Thumb continuation.
	_ARMSetMode(cpu, MODE_THUMB);
	cpu->gprs[ARM_PC] = 0x03000ADC;
	ThumbWritePC(cpu);

	++gsHleJumpSuccessCount;
	return true;
}

// ON in production. Each real-jump path has its own flag so any one can be
// switched off independently if it ever sounds wrong.
bool gsHleJumpBlock1Enabled = GS_HLE_JUMP_DEFAULT && ((GS_HLE_PATH_MASK >> 1) & 1);
static int gsHleJumpBlock1AttemptCount = 0;
static int gsHleJumpBlock1SuccessCount = 0;

// Block1 counterpart of gsTryRealJump above -- same mechanism (write the
// real mix accumulator, patch the 3 channel struct fields, redirect the CPU
// into the shared Thumb continuation), but for type&0x40 ipByte==0 channels
// via gsSynthBlock1Predict, instead of gsFastPredict's landmarks=05 main
// loop. Built only after gsJumpValidationPrepareBlock1/CheckBlock1 confirmed
// all 3 write-back formulas bit-exact (430/430, 0 mismatches, after fixing a
// false-positive bug in that validator -- see its own comment) on top of the
// already-1000+-sample-validated accumulator math.
bool gsTryRealJumpBlock1(struct GBA* gba, struct ARMCore* cpu, const uint32_t regs[17]) {
	if (!gsHleJumpBlock1Enabled) {
		return false;
	}
	uint32_t r4chan = regs[4];
	if (!gba->memory.wram || r4chan < 0x02000000 || r4chan + 64 > 0x02040000) {
		return false;
	}
	// Mandatory gate (see gsJumpValidationPrepareBlock1's comment): without
	// this, gsSynthBlock1Predict can "succeed" on an ordinary PCM/main-loop
	// channel whose ROM data coincidentally has byte[1]==0, which never
	// actually takes the Block1 branch in real hardware. Checking type&0x40
	// here (and excluding 0x08, mirroring gsComputeEligibility's type&0x48)
	// is what makes this safe to point at real memory.
	const uint8_t* chanTypeCheck = (const uint8_t*) gba->memory.wram + (r4chan - 0x02000000);
	uint8_t type = chanTypeCheck[1];
	if (!(type & 0x40) || (type & 0x08)) {
		return false;
	}
	++gsHleJumpBlock1AttemptCount;
	int32_t accResult[GS_SHADOW_SAMPLES];
	uint32_t finalPhase, finalCount, finalPtr;
	if (!gsSynthBlock1Predict(gba, regs, accResult, NULL, &finalPhase, &finalCount, &finalPtr, NULL, NULL)) {
		return false;
	}

	uint32_t r5mix = regs[5];
	// gsSynthBlock1Predict already validated r4chan/r5mix bounds internally
	// before succeeding, but this function writes real memory, so re-check
	// explicitly here too -- same defensive pattern as gsTryRealJump above.
	if (!gba->memory.iwram || r5mix < 0x03000000 || r5mix + GS_SHADOW_SAMPLES * 4 > 0x03008000) {
		return false;
	}

	// Write the mix result.
	memcpy((uint8_t*) gba->memory.iwram + (r5mix - 0x03000000), accResult, sizeof(accResult));

	// Patch the 3 channel struct fields -- formulas confirmed empirically
	// via gsJumpValidationPrepareBlock1/CheckBlock1 (430/430 real-hardware
	// matches): fw = final phase, count = r2a (count + byteCP3<<24 from the
	// Block1 precompute, NOT simply decremented), currentPointer = entry
	// pointer unchanged (NOT -1, despite the disassembly's "sub r3,r3,#1" --
	// same kind of cancellation already found for the landmarks=05 path).
	uint8_t* chan = (uint8_t*) gba->memory.wram + (r4chan - 0x02000000);
	memcpy(chan + 0x1C, &finalPhase, 4);
	memcpy(chan + 0x18, &finalCount, 4);
	memcpy(chan + 0x28, &finalPtr, 4);

	// Restore r4/r9/ip/sp to their exact entry-time values, same as
	// gsTryRealJump.
	cpu->gprs[4] = (int32_t) regs[4];
	cpu->gprs[9] = (int32_t) regs[9];
	cpu->gprs[12] = (int32_t) regs[12];
	cpu->gprs[13] = (int32_t) regs[13];

	// Jump to the real Thumb continuation -- same landing spot as the
	// landmarks=05 path, since Block1's own loop unconditionally falls into
	// the exact same shared epilogue (0x300096c -> 0x3000acc -> 0x3000ad4)
	// before this point.
	_ARMSetMode(cpu, MODE_THUMB);
	cpu->gprs[ARM_PC] = 0x03000ADC;
	ThumbWritePC(cpu);

	++gsHleJumpBlock1SuccessCount;
	return true;
}

// ON in production (validated 2026-10-17: mixer 1300+/1300+, write-back
// 4016/4016 excluding the loop-restart case).
bool gsHleJumpBucket1Enabled = GS_HLE_JUMP_DEFAULT && ((GS_HLE_PATH_MASK >> 2) & 1);
static int gsHleJumpBucket1AttemptCount = 0;
static int gsHleJumpBucket1SuccessCount = 0;

// Bucket-1 counterpart of gsTryRealJump/gsTryRealJumpBlock1 above -- same
// mechanism (write the real mix accumulator, patch the 3 channel struct
// fields, redirect the CPU into the shared Thumb continuation), but for
// landmarks=07 channels landing in the middle pitch bucket
// (0x800000<=step<0x1000000) via gsSynthBucket1PredictV2, instead of
// gsFastPredict's landmarks=05 main loop or gsSynthBlock1Predict's type&0x40
// case. Built only after gsJumpValidationPrepareBucket1/CheckBucket1
// confirmed the write-back formula bit-exact (4016/4016, 0 mismatches) on
// top of the already-1300+-sample-validated accumulator math.
bool gsTryRealJumpBucket1(struct GBA* gba, struct ARMCore* cpu, const uint32_t regs[17]) {
	if (!gsHleJumpBucket1Enabled) {
		return false;
	}
	uint32_t r2count = regs[2];
	uint32_t r3ptr = regs[3];
	uint32_t r4chan = regs[4];
	uint32_t r12divfreq = regs[12];
	if (!gba->memory.wram || r4chan < 0x02000000 || r4chan + 64 > 0x02040000) {
		return false;
	}
	// Mirrors gsComputeEligibility's own type&0x48 exclusion -- bucket 1 is
	// only ever reached for channels that already passed that gate for the
	// landmarks=05 path too (a type&0x40/0x08 channel never lands here in
	// real hardware), but check explicitly anyway before writing real memory,
	// same defensive style as gsTryRealJumpBlock1's own type&0x40 check.
	const uint8_t* chanTypeCheck = (const uint8_t*) gba->memory.wram + (r4chan - 0x02000000);
	if (chanTypeCheck[1] & 0x48) {
		return false;
	}
	++gsHleJumpBucket1AttemptCount;
	int32_t accResult[GS_SHADOW_SAMPLES];
	uint32_t finalPhase, finalRomPos;
	if (!gsSynthBucket1PredictV2(gba, regs, accResult, NULL, &finalPhase, &finalRomPos)) {
		return false;
	}
	uint32_t numFetches = finalRomPos - r3ptr;
	// EXCLUSION (see gsJumpValidationPrepareBucket1's matching comment): the
	// count write-back formula below only holds when entryCount >= numFetches
	// -- the sample-loop/restart case (note ending or looping within this
	// call) is deliberately left to the normal interpreter, same as
	// gsFastPredict's own `r2count <= r0v` eligibility bailout.
	if (r2count < numFetches) {
		return false;
	}

	uint32_t r5mix = regs[5];
	// gsSynthBucket1PredictV2 already validated r4chan/r5mix bounds
	// internally before succeeding, but this function writes real memory, so
	// re-check explicitly here too -- same defensive pattern as the other 2
	// real-jump functions.
	if (!gba->memory.iwram || r5mix < 0x03000000 || r5mix + GS_SHADOW_SAMPLES * 4 > 0x03008000) {
		return false;
	}

	// Write the mix result.
	memcpy((uint8_t*) gba->memory.iwram + (r5mix - 0x03000000), accResult, sizeof(accResult));

	// Patch the 3 channel struct fields -- formulas confirmed empirically via
	// gsJumpValidationPrepareBucket1/CheckBucket1 (4016/4016 real-hardware
	// matches): fw = final phase, count = entryCount - numFetches + 1 (the
	// "+1" not mechanically understood, same evidence-over-explanation
	// standard as the rest of this file), currentPointer = entry pointer
	// unchanged.
	uint32_t finalCount = r2count - numFetches + 1;
	uint8_t* chan = (uint8_t*) gba->memory.wram + (r4chan - 0x02000000);
	memcpy(chan + 0x1C, &finalPhase, 4);
	memcpy(chan + 0x18, &finalCount, 4);
	// The pointer advances by exactly what count drops: numFetches - 1 here
	// (hence the "+1" in the count formula above). Confirmed 2026-10-21.
	uint32_t finalPtr = finalRomPos - 1;
	memcpy(chan + 0x28, &finalPtr, 4);
	(void) r12divfreq;

	// Restore r4/r9/ip/sp to their exact entry-time values, same as the other
	// 2 real-jump functions.
	cpu->gprs[4] = (int32_t) regs[4];
	cpu->gprs[9] = (int32_t) regs[9];
	cpu->gprs[12] = (int32_t) regs[12];
	cpu->gprs[13] = (int32_t) regs[13];

	// Jump to the real Thumb continuation -- same landing spot as the other 2
	// paths, since bucket 1's own loop unconditionally falls into the exact
	// same shared epilogue (0x300096c -> 0x3000acc -> 0x3000ad4) before this
	// point (confirmed: this file's gsShadowRun already traces every bucket-1
	// call through GS_EXIT_PC=0x3000970 to get its own ground truth).
	_ARMSetMode(cpu, MODE_THUMB);
	cpu->gprs[ARM_PC] = 0x03000ADC;
	ThumbWritePC(cpu);

	++gsHleJumpBucket1SuccessCount;
	return true;
}

// ON in production (validated 2026-10-17: mixer and write-back 2956/2956).
bool gsHleJumpTypeFixEnabled = GS_HLE_JUMP_DEFAULT && ((GS_HLE_PATH_MASK >> 3) & 1);
static int gsHleJumpTypeFixAttemptCount = 0;
static int gsHleJumpTypeFixSuccessCount = 0;

// TONEDATA_TYPE_FIX counterpart of gsTryRealJump/gsTryRealJumpBlock1/
// gsTryRealJumpBucket1 above. Structurally simpler than the other 3: no fw
// write (this path has no phase concept, confirmed unchanged), and the real
// routine's own epilogue (0x3000ac8-0x3000ad4) already does its own
// count/ptr stores before falling into the exact same ARM->Thumb landing
// spot (0x3000adc) as every other path -- built only after
// gsJumpValidationPrepareTypeFix/CheckTypeFix confirmed both the write-back
// AND the full 352-sample accumulator bit-exact (2956/2956, 0 mismatches).
bool gsTryRealJumpTypeFix(struct GBA* gba, struct ARMCore* cpu, const uint32_t regs[17]) {
	if (!gsHleJumpTypeFixEnabled) {
		return false;
	}
	uint32_t r2count = regs[2];
	uint32_t r3ptr = regs[3];
	uint32_t r4chan = regs[4];
	if (!gba->memory.wram || r4chan < 0x02000000 || r4chan + 64 > 0x02040000) {
		return false;
	}
	// Mirrors gsSynthTypeFixPredict's own type&0x08 (and not type&0x40) gate --
	// check explicitly again here too before writing real memory, same
	// defensive style as the other 3 real-jump functions.
	const uint8_t* chanTypeCheck = (const uint8_t*) gba->memory.wram + (r4chan - 0x02000000);
	uint8_t typeCheck = chanTypeCheck[1];
	if (!(typeCheck & 0x08) || (typeCheck & 0x40)) {
		return false;
	}
	++gsHleJumpTypeFixAttemptCount;
	int32_t accResult[GS_SHADOW_SAMPLES];
	uint32_t finalCount, finalPtr;
	if (!gsSynthTypeFixPredict(gba, regs, accResult, NULL, &finalCount, &finalPtr)) {
		return false;
	}

	uint32_t r5mix = regs[5];
	// gsSynthTypeFixPredict already validated r4chan/r5mix bounds internally
	// before succeeding, but this function writes real memory, so re-check
	// explicitly here too -- same defensive pattern as the other 3 real-jump
	// functions.
	if (!gba->memory.iwram || r5mix < 0x03000000 || r5mix + GS_SHADOW_SAMPLES * 4 > 0x03008000) {
		return false;
	}

	// Write the mix result.
	memcpy((uint8_t*) gba->memory.iwram + (r5mix - 0x03000000), accResult, sizeof(accResult));

	// Patch the 2 channel struct fields this path actually touches -- fw
	// (chan+0x1C) deliberately left alone, confirmed unchanged (2956/2956).
	uint8_t* chan = (uint8_t*) gba->memory.wram + (r4chan - 0x02000000);
	memcpy(chan + 0x18, &finalCount, 4);
	memcpy(chan + 0x28, &finalPtr, 4);
	(void) r2count;
	(void) r3ptr;

	// Restore r4/r9/ip/sp to their exact entry-time values, same as the other
	// 3 real-jump functions.
	cpu->gprs[4] = (int32_t) regs[4];
	cpu->gprs[9] = (int32_t) regs[9];
	cpu->gprs[12] = (int32_t) regs[12];
	cpu->gprs[13] = (int32_t) regs[13];

	// Jump to the real Thumb continuation -- same landing spot as the other 3
	// paths.
	_ARMSetMode(cpu, MODE_THUMB);
	cpu->gprs[ARM_PC] = 0x03000ADC;
	ThumbWritePC(cpu);

	++gsHleJumpTypeFixSuccessCount;
	return true;
}

// ON in production (validated 2026-10-17: mixer 118/118, write-back 18/18 --
// the smallest sample of all the paths).
bool gsHleJumpBucket2Enabled = GS_HLE_JUMP_DEFAULT && ((GS_HLE_PATH_MASK >> 4) & 1);
static int gsHleJumpBucket2AttemptCount = 0;
static int gsHleJumpBucket2SuccessCount = 0;

// Bucket-2 counterpart of gsTryRealJump/Block1/Bucket1/TypeFix above -- same
// mechanism (write the real mix accumulator, patch the 3 channel struct
// fields, redirect the CPU into the shared Thumb continuation), for
// landmarks=07 channels landing in the high pitch bucket (step>=0x1000000)
// via gsSynthBucket2PredictV2. Built only after
// gsJumpValidationPrepareBucket2/CheckBucket2 confirmed the write-back
// formula bit-exact (18/18, 0 mismatches) on top of the already-confirmed
// mixer math (118/118).
bool gsTryRealJumpBucket2(struct GBA* gba, struct ARMCore* cpu, const uint32_t regs[17]) {
	if (!gsHleJumpBucket2Enabled) {
		return false;
	}
	uint32_t r2count = regs[2];
	uint32_t r3ptr = regs[3];
	uint32_t r4chan = regs[4];
	if (!gba->memory.wram || r4chan < 0x02000000 || r4chan + 64 > 0x02040000) {
		return false;
	}
	// Mirrors gsComputeEligibility's own type&0x48 exclusion -- bucket 2 is
	// only ever reached for channels that already passed that gate for the
	// landmarks=05 path too, but check explicitly anyway before writing real
	// memory, same defensive style as the other 3 real-jump functions.
	const uint8_t* chanTypeCheck = (const uint8_t*) gba->memory.wram + (r4chan - 0x02000000);
	if (chanTypeCheck[1] & 0x48) {
		return false;
	}
	++gsHleJumpBucket2AttemptCount;
	int32_t accResult[GS_SHADOW_SAMPLES];
	uint32_t finalPhase, finalRomPos;
	if (!gsSynthBucket2PredictV2(gba, regs, accResult, NULL, &finalPhase, &finalRomPos)) {
		return false;
	}
	uint32_t numFetches = finalRomPos - r3ptr;
	// EXCLUSION (see gsJumpValidationPrepareBucket2's matching comment): the
	// count write-back formula below only holds when entryCount >=
	// numFetches -- the sample-loop/restart case is deliberately left to the
	// normal interpreter, same as every other real-jump path in this file.
	if (r2count < numFetches) {
		return false;
	}

	uint32_t r5mix = regs[5];
	// gsSynthBucket2PredictV2 already validated r4chan/r5mix bounds
	// internally before succeeding, but this function writes real memory, so
	// re-check explicitly here too -- same defensive pattern as the other 3
	// real-jump functions.
	if (!gba->memory.iwram || r5mix < 0x03000000 || r5mix + GS_SHADOW_SAMPLES * 4 > 0x03008000) {
		return false;
	}

	// Write the mix result.
	memcpy((uint8_t*) gba->memory.iwram + (r5mix - 0x03000000), accResult, sizeof(accResult));

	// Patch the 3 channel struct fields -- formulas confirmed empirically via
	// gsJumpValidationPrepareBucket2/CheckBucket2 (18/18 real-hardware
	// matches): fw = final phase, count = entryCount - numFetches (no "+1",
	// unlike bucket 1 -- confirmed real=pred+1 with the "+1" formula, fixed
	// by removing it), currentPointer = entry pointer unchanged.
	uint32_t finalCount = r2count - numFetches;
	uint8_t* chan = (uint8_t*) gba->memory.wram + (r4chan - 0x02000000);
	memcpy(chan + 0x1C, &finalPhase, 4);
	memcpy(chan + 0x18, &finalCount, 4);
	// The pointer advances by exactly what count drops (numFetches here, no
	// "+1" unlike bucket 1). See gsTryRealJump.
	memcpy(chan + 0x28, &finalRomPos, 4);

	// Restore r4/r9/ip/sp to their exact entry-time values, same as the
	// other 3 real-jump functions.
	cpu->gprs[4] = (int32_t) regs[4];
	cpu->gprs[9] = (int32_t) regs[9];
	cpu->gprs[12] = (int32_t) regs[12];
	cpu->gprs[13] = (int32_t) regs[13];

	// Jump to the real Thumb continuation -- same landing spot as the other
	// 3 paths.
	_ARMSetMode(cpu, MODE_THUMB);
	cpu->gprs[ARM_PC] = 0x03000ADC;
	ThumbWritePC(cpu);

	++gsHleJumpBucket2SuccessCount;
	return true;
}

// ON in production. In practice its calls all hit gsFastPredict's
// early-exit bailout and are handled by gsTryRealJumpEarlyExit instead.
bool gsHleJumpBucket0Enabled = GS_HLE_JUMP_DEFAULT && ((GS_HLE_PATH_MASK >> 5) & 1);
static int gsHleJumpBucket0AttemptCount = 0;
static int gsHleJumpBucket0SuccessCount = 0;

// Bucket-0 (step<0x800000, low/normal pitch) landmarks=07 (cache-miss)
// real-jump. Reuses gsFastPredict directly with a literal landmarks=0x07
// (see gsJumpValidationPrepareBucket0's own comment for why that's safe)
// and the SAME bucket-agnostic write-back formula gsTryRealJump's own
// landmarks=05 path already uses in production (extraDecrement=0 for
// bucket 0) -- this is deliberately NOT a new formula, just extending an
// already-confirmed one to a case it was previously gated away from by
// gsComputeEligibility's cache-match requirement.
bool gsTryRealJumpBucket0(struct GBA* gba, struct ARMCore* cpu, const uint32_t regs[17]) {
	if (!gsHleJumpBucket0Enabled) {
		return false;
	}
	uint32_t r4chan = regs[4];
	if (!gba->memory.wram || r4chan < 0x02000000 || r4chan + 64 > 0x02040000) {
		return false;
	}
	const uint8_t* chanTypeCheck = (const uint8_t*) gba->memory.wram + (r4chan - 0x02000000);
	if (chanTypeCheck[1] & 0x48) {
		return false;
	}
	uint32_t frequency;
	memcpy(&frequency, chanTypeCheck + 0x20, 4);
	uint32_t step = regs[12] * frequency;
	if (((int32_t) (step - 0x800000u)) >= 0) { // not bucket 0 -- leave to the other real-jump paths
		return false;
	}
	++gsHleJumpBucket0AttemptCount;
	int32_t accResult[GS_SHADOW_SAMPLES];
	uint32_t finalPhase, finalRomPos;
	int fpReason = 0;
	if (!gsFastPredict(gba, regs, accResult, 0x07, &finalPhase, &finalRomPos, &fpReason, false)) {
		return false;
	}

	uint32_t r5mix = regs[5];
	uint32_t r2count = regs[2];
	uint32_t r3ptr = regs[3];
	if (!gba->memory.iwram || r5mix < 0x03000000 || r5mix + GS_SHADOW_SAMPLES * 4 > 0x03008000) {
		return false;
	}

	memcpy((uint8_t*) gba->memory.iwram + (r5mix - 0x03000000), accResult, sizeof(accResult));

	uint32_t numFetches = finalRomPos - r3ptr;
	uint32_t finalCount = r2count - numFetches; // extraDecrement=0 for bucket 0, confirmed
	uint8_t* chan = (uint8_t*) gba->memory.wram + (r4chan - 0x02000000);
	memcpy(chan + 0x1C, &finalPhase, 4);
	memcpy(chan + 0x18, &finalCount, 4);
	memcpy(chan + 0x28, &finalRomPos, 4); // advanced pointer, see gsTryRealJump

	cpu->gprs[4] = (int32_t) regs[4];
	cpu->gprs[9] = (int32_t) regs[9];
	cpu->gprs[12] = (int32_t) regs[12];
	cpu->gprs[13] = (int32_t) regs[13];

	_ARMSetMode(cpu, MODE_THUMB);
	cpu->gprs[ARM_PC] = 0x03000ADC;
	ThumbWritePC(cpu);

	++gsHleJumpBucket0SuccessCount;
	return true;
}

// ---- Learned-L early-exit cache (2026-10-17) ----
// The early-exit write-back formula is realCount == ((entryCount-numFetches)
// mod L), with a 0 remainder mapping to L itself -- confirmed empirically
// across dozens of real captures (see earlyexit_writeback.log). L is the
// per-note loop period and is provably constant per note (same loopStartPtr
// == chan+0x24 always gives the same L), but extensive attempts to find L as
// a static value in the WaveData ROM header or the channel struct failed
// (see STATUS.md and loopsource.log/looptable.log) -- the header bytes near
// loopStartPtr don't contain it in any offset that held up across the 2
// notes tested. Rather than keep guessing at the ROM format, L is LEARNED
// live: whenever we don't yet trust a note's L (or the feature is off), we
// let the real CPU execute the call normally and read the channel's own
// count field at chan+0x18 the next time we see that SAME loopStartPtr --
// that's the real, authoritative result of the previous call, no
// interpreter needed. A plain cumulative GCD over every sample ever seen is
// fragile, though: a single bad sample (e.g. a note RESTARTING on the same
// channel slot with a coincidentally-identical loopStartPtr, or an
// intermediate call missed because its frame wasn't slow so
// gsEntryWatch's whole block got skipped and chan+0x18 got overwritten
// twice between our observations) can collapse the running GCD to 1 and it
// can never recover -- the first real capture round hit exactly this:
// loopStartPtr=80FF848 correctly learned L=21, then later samples dragged
// it down to the degenerate L=1 (see lcache_learned.log). Instead, keep a
// small ROLLING window of the last few deltas and recompute the GCD fresh
// from just that window each time -- a bad sample ages out after
// GS_LCACHE_RING_SIZE more good ones, and the system can recover. Only
// trust a window-GCD (always requiring >1, since a loop period of 1
// sample is physically nonsensical and is exactly the degenerate failure
// mode above) once it has stayed IDENTICAL across several consecutive
// recomputations.
#define GS_LCACHE_SIZE 64
#define GS_LCACHE_RING_SIZE 8
#define GS_LCACHE_MIN_STABLE 4
struct GsLCacheEntry {
	uint32_t loopStartPtr;
	bool active;
	uint32_t deltaRing[GS_LCACHE_RING_SIZE];
	int deltaCount;
	int deltaPos;
	uint32_t lastWindowGcd;
	int matchStreak;
	// Second round of real captures (2026-10-17) showed the rolling window
	// alone still oscillates even once it's "stable" for 4 calls in a row --
	// loopStartPtr=80FF848 kept flip-flopping between the correct L=21 and
	// divisors/multiples of it (3, 7, 105, 231) depending on which 8 deltas
	// happened to be in the window, because deltas that are themselves a
	// multiple of a larger-than-21 factor can transiently dominate a small
	// window. Once a window-GCD first reaches the stability bar with a FULL
	// window of real samples, lock it in as confirmedL and stop
	// re-evaluating -- the first such lock has matched the hand-derived L
	// in both notes tested so far, and locking avoids ever acting on one of
	// the noisy in-between values.
	bool confirmedLocked;
	uint32_t confirmedL;
	int matchCount;
	int mismatchCount;
	bool havePending;
	uint32_t pendingEntryCount;
	uint32_t pendingNumFetches;
	// Channel the pending prediction came from. The cache is keyed by note
	// (loopStartPtr), but the same note can play on several channels at once
	// (chords); reading another channel's count would yield a bogus delta.
	uint32_t pendingChan;
};
static struct GsLCacheEntry gsLCache[GS_LCACHE_SIZE];

static uint32_t gsGcdU32(uint32_t a, uint32_t b) {
	while (b != 0) {
		uint32_t t = b;
		b = a % b;
		a = t;
	}
	return a;
}

// Returns NULL if the cache is completely full of CONFIRMED, LOCKED notes
// and this is a never-seen-before loopStartPtr -- see the caller's own
// comment: refusing to evict a locked entry is the safe choice (that note
// just doesn't get the fast path this time, same as if learning hadn't
// finished yet), whereas evicting one silently destroyed its confirmed L
// and forced a from-scratch relearn that could -- and in one real session
// did -- lock onto a wrong value (811A878 relearned L=2 after its correct
// L=42 was evicted, which would have corrupted audio once the jump used
// it). Unconfirmed (still-learning) entries remain evictable, preferring
// the one with the least progress (smallest deltaCount) so the least work
// is thrown away.
static struct GsLCacheEntry* gsLCacheFind(uint32_t loopStartPtr) {
	int freeSlot = -1;
	int evictSlot = -1;
	int evictSlotProgress = GS_LCACHE_RING_SIZE + 1;
	int i;
	for (i = 0; i < GS_LCACHE_SIZE; ++i) {
		if (gsLCache[i].active && gsLCache[i].loopStartPtr == loopStartPtr) {
			return &gsLCache[i];
		}
		if (!gsLCache[i].active) {
			if (freeSlot < 0) {
				freeSlot = i;
			}
			continue;
		}
		if (!gsLCache[i].confirmedLocked && gsLCache[i].deltaCount < evictSlotProgress) {
			evictSlot = i;
			evictSlotProgress = gsLCache[i].deltaCount;
		}
	}
	int useSlot = freeSlot >= 0 ? freeSlot : evictSlot;
	if (useSlot < 0) {
		return NULL; // every slot is active AND confirmedLocked -- don't evict
	}
	memset(&gsLCache[useSlot], 0, sizeof(gsLCache[useSlot]));
	gsLCache[useSlot].loopStartPtr = loopStartPtr;
	gsLCache[useSlot].active = true;
	return &gsLCache[useSlot];
}

// Pushes a new delta magnitude into the entry's rolling window and
// recomputes the window's GCD from scratch. Returns the fresh GCD (0 if the
// window is still too small to mean anything).
static uint32_t gsLCachePushDelta(struct GsLCacheEntry* ent, uint32_t mag) {
	ent->deltaRing[ent->deltaPos % GS_LCACHE_RING_SIZE] = mag;
	++ent->deltaPos;
	if (ent->deltaCount < GS_LCACHE_RING_SIZE) {
		++ent->deltaCount;
	}
	if (ent->deltaCount < 2) {
		return 0;
	}
	int n = ent->deltaCount;
	uint32_t g = ent->deltaRing[0];
	int i;
	for (i = 1; i < n; ++i) {
		g = gsGcdU32(g, ent->deltaRing[i]);
	}
	return g;
}

int gsLCacheLearnCount = 0;
int gsLCacheTrustedCount = 0;

// ON for Azahar testing (2026-10-17): learning phase confirmed sane --
// lcache_learned.log showed clean single-lock-per-note behavior (L=21/42
// both matching hand-derivation), and lcache_single_check.log showed 0
// mismatches across ~4873 single-call validations within the "<=5 wraps"
// safe zone the risky-wraps guard above enforces. Same ladder as every
// other real-jump flag: confirm by ear here, only then consider the real
// console.
bool gsHleJumpEarlyExitEnabled = GS_HLE_JUMP_DEFAULT && ((GS_HLE_PATH_MASK >> 6) & 1);

bool gsTryRealJumpEarlyExit(struct GBA* gba, struct ARMCore* cpu, const uint32_t regs[17]) {
	uint32_t r2count = regs[2];
	uint32_t r4chan = regs[4];
	uint32_t r8n = regs[8];
	if (!gba->memory.wram || r4chan < 0x02000000 || r4chan + 64 > 0x02040000 || r8n != GS_SHADOW_SAMPLES) {
		return false;
	}
	uint8_t* chan = (uint8_t*) gba->memory.wram + (r4chan - 0x02000000);
	if (chan[1] & 0x48) { // TypeFix's own domain (0x08), plus the usual 0x48 exclusion
		return false;
	}
	if (r2count == 0) { // distinct idle/bookkeeping case, not handled here
		return false;
	}
	uint32_t fw, frequency;
	memcpy(&fw, chan + 0x1C, 4);
	memcpy(&frequency, chan + 0x20, 4);
	uint32_t step = regs[12] * frequency;
	uint64_t prod = (uint64_t) step * (uint64_t) r8n + (uint64_t) fw;
	uint32_t r0v = ((uint32_t) prod >> 23) | ((uint32_t) (prod >> 32) << 9);
	if (r2count > r0v) { // not the early-exit case -- leave it to Bucket0/1/2
		return false;
	}
	int32_t accResult[GS_SHADOW_SAMPLES];
	uint32_t finalPhase, finalRomPos;
	int fpReason = 0;
	if (!gsFastPredict(gba, regs, accResult, 0x07, &finalPhase, &finalRomPos, &fpReason, true)) {
		return false;
	}
	uint32_t r3ptr = regs[3];
	uint32_t numFetches = finalRomPos - r3ptr;
	uint32_t loopStartPtr;
	memcpy(&loopStartPtr, chan + 0x24, 4);
	struct GsLCacheEntry* ent = gsLCacheFind(loopStartPtr);
	if (!ent) {
		// Cache is full of OTHER confirmed/locked notes -- safe fallback,
		// just don't optimize this one right now (see gsLCacheFind's own
		// comment for why we refuse to evict a locked entry instead).
		return false;
	}

	// Consume any pending prediction from the previous call to this SAME
	// note on this SAME channel -- the channel's count field right now (before
	// this call writes anything) is that previous call's real result.
	if (ent->havePending && ent->pendingChan == r4chan) {
		uint32_t realCount;
		memcpy(&realCount, chan + 0x18, 4);
		// This whole "already locked" branch is pure validation/logging --
		// it doesn't feed back into confirmedL or the jump decision at all
		// (that's computed fresh below from THIS call's own regs[2]/
		// numFetches once trustworthy), so it's GATED entirely behind
		// GS_DIAGNOSTICS now (2026-10-17): real hardware showed even
		// capped, infrequent SD fopen/fprintf/fclose calls add up to
		// measurable fps cost on real 3DS SD I/O, and this path added both
		// arithmetic AND (capped) file I/O for zero gameplay benefit in a
		// clean build.
#ifdef GS_DIAGNOSTICS
		if (ent->confirmedLocked) {
			int64_t rem0 = ((int64_t) ent->pendingEntryCount - (int64_t) ent->pendingNumFetches) %
				(int64_t) ent->confirmedL;
			if (rem0 < 0) { rem0 += ent->confirmedL; }
			if (rem0 == 0) { rem0 = ent->confirmedL; }
			bool match = ((uint32_t) rem0 == realCount);
			if (match) {
				++ent->matchCount;
			} else {
				++ent->mismatchCount;
				static int gsLCacheMismatchLogCount = 0;
				if (gsLCacheMismatchLogCount < 50) {
					++gsLCacheMismatchLogCount;
					FILE* mf = fopen("sdmc:/3ds/mgba/lcache_mismatch.log", "a");
					if (mf) {
						fprintf(mf, "loopStartPtr=%X L=%u pred=%u real=%X entryCount=%X numFetches=%u\n",
							loopStartPtr, ent->confirmedL, (uint32_t) rem0, realCount, ent->pendingEntryCount,
							ent->pendingNumFetches);
						fclose(mf);
					}
				}
			}
		} else
#endif
		if (!ent->confirmedLocked) {
			int64_t delta = (int64_t) ent->pendingEntryCount - (int64_t) ent->pendingNumFetches - (int64_t) realCount;
			uint32_t mag = (uint32_t) (delta < 0 ? -delta : delta);
			// mag==0 means no wrap happened at all between the two
			// observations (uninformative, not wrong -- skip); mag==1 is
			// the degenerate noise signature from a missed intermediate
			// call or a note restart on the same loopStartPtr, so it's
			// deliberately NOT fed into the window either (see
			// gsLCachePushDelta's own comment).
			if (mag > 1) {
				uint32_t freshGcd = gsLCachePushDelta(ent, mag);
				if (freshGcd > 1 && freshGcd == ent->lastWindowGcd) {
					++ent->matchStreak;
				} else {
					ent->matchStreak = 1;
				}
				ent->lastWindowGcd = freshGcd;
				// Lock on the FIRST time a window-GCD stays stable across
				// GS_LCACHE_MIN_STABLE recomputations with a FULL window of
				// real samples -- second capture round showed the window
				// alone keeps oscillating between the true L and its
				// divisors/multiples (3/7/21/105/231 for one note) even
				// after looking "stable" for a few calls, so this locks
				// in once and stops re-evaluating, rather than trusting
				// every later re-stabilization (which is how the noisy
				// values got through before).
				if (!ent->confirmedLocked && ent->lastWindowGcd > 1 && ent->matchStreak >= GS_LCACHE_MIN_STABLE &&
					ent->deltaCount >= GS_LCACHE_RING_SIZE) {
					ent->confirmedLocked = true;
					ent->confirmedL = ent->lastWindowGcd;
#ifdef GS_DIAGNOSTICS
					// One-time-per-note, capped at 100 total -- already
					// confirmed sane on Azahar, so gated out of the clean
					// build too rather than assuming "it's rare, it's fine"
					// given how sensitive real SD I/O turned out to be.
					static int gsLCacheLearnedLogCount = 0;
					if (gsLCacheLearnedLogCount < 100) {
						++gsLCacheLearnedLogCount;
						FILE* lf = fopen("sdmc:/3ds/mgba/lcache_learned.log", "a");
						if (lf) {
							fprintf(lf, "loopStartPtr=%X L=%u LOCKED\n", loopStartPtr, ent->confirmedL);
							fclose(lf);
						}
					}
#endif
				}
			}
		}
	}

	bool trustworthy = ent->confirmedLocked;
	// Single-call validation (lcache_single_check.log, 2026-10-17) found 8
	// mismatches out of ~4225 checks (99.8% match) -- ALL 8 on the same
	// note (loopStartPtr=811A878, L=42) and ALL at numFetches near 352-353,
	// i.e. ~8+ wraps within one call. Root cause not yet understood (could
	// be a rare secondary wrap effect, or gsFastPredict's own numFetches
	// edge case at very high step) -- rather than guess, stay out of that
	// specific danger zone: skip the jump (let the real CPU handle it) once
	// more than a handful of wraps are implied, where every validated
	// sample had few wraps.
	if (trustworthy && ent->confirmedL > 0 && numFetches / ent->confirmedL > 5) {
		trustworthy = false;
	}
	if (!trustworthy || !gsHleJumpEarlyExitEnabled) {
		++gsLCacheLearnCount;
		ent->havePending = true;
		ent->pendingEntryCount = r2count;
		ent->pendingNumFetches = numFetches;
		ent->pendingChan = r4chan;
		return false;
	}

	uint32_t r5mix = regs[5];
	if (!gba->memory.iwram || r5mix < 0x03000000 || r5mix + GS_SHADOW_SAMPLES * 4 > 0x03008000) {
		ent->havePending = true;
		ent->pendingEntryCount = r2count;
		ent->pendingNumFetches = numFetches;
		ent->pendingChan = r4chan;
		return false;
	}
	memcpy((uint8_t*) gba->memory.iwram + (r5mix - 0x03000000), accResult, sizeof(accResult));

	int64_t rem = ((int64_t) r2count - (int64_t) numFetches) % (int64_t) ent->confirmedL;
	if (rem < 0) {
		rem += ent->confirmedL;
	}
	if (rem == 0) {
		rem = ent->confirmedL;
	}
	uint32_t finalCount = (uint32_t) rem;
	memcpy(chan + 0x1C, &finalPhase, 4);
	memcpy(chan + 0x18, &finalCount, 4);
	// currentPointer (chan+0x28) stays unchanged, same convention as every
	// other real-jump path in this file.

	// Once locked, L is never re-evaluated in a clean build (only diagnostics
	// builds compare it against later observations). That's deliberate: calls
	// on non-slow frames run on the interpreter unseen, so a later count can
	// legitimately disagree, and unlocking on that would thrash. The pending
	// state is only kept for the diagnostics comparison.
	ent->havePending = true;
	ent->pendingEntryCount = r2count;
	ent->pendingNumFetches = numFetches;
	ent->pendingChan = r4chan;

	cpu->gprs[4] = (int32_t) regs[4];
	cpu->gprs[9] = (int32_t) regs[9];
	cpu->gprs[12] = (int32_t) regs[12];
	cpu->gprs[13] = (int32_t) regs[13];

	_ARMSetMode(cpu, MODE_THUMB);
	cpu->gprs[ARM_PC] = 0x03000ADC;
	ThumbWritePC(cpu);

	++gsLCacheTrustedCount;
	return true;
}

// Direct, budget-free capture for the early-exit/alternate-entry path
// (gsFastPredict's own reasonOut=5, `r2count<=r0v`) -- gsShadowPredict's
// shared GS_SHADOW_MAX=1200 budget was confirmed exhausted by far more
// common channel types before ever reaching one of these calls (same
// "1384 of 1200... skipped" symptom the type40 investigation hit earlier),
// so this bypasses that budget entirely and calls gsShadowRun directly,
// gated by cheaply re-deriving the SAME r0v<r2count condition
// gsFastPredict already uses (no instruction stepping needed to decide
// whether to bother). GS_DIAGNOSTICS-only (needs gsShadowRun).
#ifdef GS_DIAGNOSTICS
void gsCaptureEarlyExitDirect(struct GBA* gba, const uint32_t regs[17]) {
	static int gsEarlyExitZeroCount = 0;
	static int gsEarlyExitPartialCount = 0;
	// Partial cap raised 6->40 (2026-10-17): the table tracer (gsLTraceTableLog)
	// needs many partial calls to pass through to gather chan->table-address
	// data points across different channels; the old cap of 6 stopped the
	// whole function (and thus the tracer) too soon.
	if (gsEarlyExitZeroCount >= 6 && gsEarlyExitPartialCount >= 40) {
		return;
	}
	if (!gba->memory.wram) {
		return;
	}
	uint32_t r2count = regs[2];
	uint32_t r4chan = regs[4];
	uint32_t r8n = regs[8];
	if (r4chan < 0x02000000 || r4chan + 64 > 0x02040000 || r8n != GS_SHADOW_SAMPLES) {
		return;
	}
	const uint8_t* chan = (const uint8_t*) gba->memory.wram + (r4chan - 0x02000000);
	if (chan[1] & 0x08) { // TypeFix has its own, unrelated, "count<352" exclusion -- skip
		return;
	}
	uint32_t fw, frequency;
	memcpy(&fw, chan + 0x1C, 4);
	memcpy(&frequency, chan + 0x20, 4);
	uint32_t step = regs[12] * frequency;
	uint64_t prod = (uint64_t) step * (uint64_t) r8n + (uint64_t) fw;
	uint32_t r1v = (uint32_t) prod >> 23;
	uint32_t r0v = r1v | ((uint32_t) (prod >> 32) << 9);
	if (r2count > r0v) { // would NOT take the early-exit path -- not what we're hunting
		return;
	}
	// Two sub-cases captured SEPARATELY (own file prefix, own cap each) --
	// first round showed r2count==0 is a distinct, very uniform sub-case
	// (landmarksHit=00, identical r3ptr/fw across different channels, looks
	// like idle/inactive channel-slot bookkeeping) that was dominating the
	// shared cap before any r2count>0 ("note actively ending mid-call")
	// sample got a turn. Capturing both, in their own buckets, so neither
	// crowds out the other -- the idle case might still be worth optimizing
	// too (it's still real CPU time every frame if the real interpreter
	// processes it), not just assumed uninteresting.
	bool isZeroCase = (r2count == 0);
	if (isZeroCase && gsEarlyExitZeroCount >= 6) {
		return;
	}
	if (!isZeroCase && gsEarlyExitPartialCount >= 40) {
		return;
	}
	int32_t predicted[GS_SHADOW_SAMPLES];
	uint32_t checkpoint[6] = {0, 0, 0, 0, 0, 0};
	int stepsTaken = 0;
	// Arm the real-load tracer for the first 2 genuine "partial" early-exit
	// calls only -- see gsLTraceLog's own comment. Not for the zero-count
	// case, that's a different (likely idle/bookkeeping) code path.
	static int gsLTraceArmedCount = 0;
	extern bool gsLTraceArmed;
	// Require a SMALL entryCount specifically (<20) -- the first attempt
	// (unfiltered) happened to capture a call that never actually needed to
	// wrap within its own 352 samples (entryCount was large enough that
	// simple linear continuation sufficed), showing nothing new. A small
	// entryCount guarantees numFetches will exceed it, forcing a real
	// mid-call wrap to show up in the trace.
	bool armedThisCall = !isZeroCase && gsLTraceArmedCount < 2 && r2count < 20;
	if (armedThisCall) {
		++gsLTraceArmedCount;
		gsLTraceArmed = true;
		FILE* mf = fopen("sdmc:/3ds/mgba/ltrace.log", "a");
		if (mf) {
			fprintf(mf, "=== call chan=%X entryCount=%X entryPtr=%X ===\n", r4chan, r2count, regs[3]);
			fclose(mf);
		}
	}
	// Companion narrow tracer: armed for EVERY "partial" call (not just the
	// first 2, and NOT restricted to small entryCount -- 2026-10-17 round
	// showed all 6 captured partial cases had r2count in the 199-237 range,
	// all well above the earlier <20 restriction, yet all of them already
	// satisfy r2count<=r0v by construction (that's this function's own
	// filter), meaning they ALL genuinely need at least one wrap. The <20
	// restriction was needlessly excluding every one of them from ever
	// arming the table tracer.) so we accumulate chan->table-address data
	// points across many different channels in one play session.
	extern bool gsLTraceTableArmed;
	extern uint32_t gsLTraceTableChan;
	extern bool gsLoopSourceDumped;
	bool tableArmedThisCall = !isZeroCase;
	if (tableArmedThisCall) {
		gsLTraceTableChan = r4chan;
		gsLTraceTableArmed = true;
		gsLoopSourceDumped = false;
	}
	bool ok = gsShadowRun(gba, regs, predicted, NULL, NULL, &stepsTaken, checkpoint, 999);
	gsLTraceArmed = false;
	gsLTraceTableArmed = false;
	if (!ok) {
		static int gsEarlyExitRunFailCount = 0;
		if (gsEarlyExitRunFailCount < 10 && !isZeroCase) {
			++gsEarlyExitRunFailCount;
			FILE* failf = fopen("sdmc:/3ds/mgba/earlyexit_runfail.log", "a");
			if (failf) {
				fprintf(failf, "#%d chan=%X r2=%X r0v=%X steps=%d landmarksHit=%02X\n", gsEarlyExitRunFailCount,
					r4chan, r2count, r0v, stepsTaken, checkpoint[0]);
				fclose(failf);
			}
		}
		return;
	}
	int captureNum = isZeroCase ? ++gsEarlyExitZeroCount : ++gsEarlyExitPartialCount;
	char fname[64];
	snprintf(fname, sizeof(fname), "sdmc:/3ds/mgba/earlyexit_%s_%d.log", isZeroCase ? "zero" : "partial",
		captureNum);
	FILE* ef = fopen(fname, "w");
	if (ef) {
		int32_t beforeAcc[GS_SHADOW_SAMPLES];
		if (gba->memory.iwram) {
			memcpy(beforeAcc, (const uint8_t*) gba->memory.iwram + 0xDF8, sizeof(beforeAcc));
		} else {
			memset(beforeAcc, 0, sizeof(beforeAcc));
		}
		fprintf(ef,
			"landmarksHit=%02X r2(count)=%X r3(ptr)=%X r4(chan)=%X r5(mix)=%X r8(n)=%X r11(fp_raw)=%X "
			"r12(divfreq)=%X type=%02X frequency=%X fw=%X r0v=%X steps=%d\n",
			checkpoint[0], regs[2], regs[3], r4chan, regs[5], regs[8], regs[11], regs[12], chan[1], frequency, fw,
			r0v, stepsTaken);
		int k;
		for (k = 0; k < GS_SHADOW_SAMPLES; ++k) {
			fprintf(ef, "%d %d %d\n", k, predicted[k], beforeAcc[k]);
		}
		fclose(ef);
	}
}
#endif

// Catch-all: called right after ALL 5 real-jump paths have declined this
// call, during an actually-slow frame (gsLastFrameWasSlow) -- i.e. this is
// a landmarks=07 (or otherwise-uncovered) call that's genuinely falling
// back to the slow interpreter RIGHT NOW, during real observed gameplay,
// instead of a synthetic/global decline-reason tally. Logs just enough to
// classify what kind of channel it is, so the remaining gap can be found by
// watching what's actually slow instead of guessing which menu action to
// trigger. Cheap (no instruction stepping, no gsShadowRun), safe to call
// unconditionally here (compiles in the clean production build too -- NOT
// gated behind GS_DIAGNOSTICS, so it stays usable on the real console).
// Dedicated file, same reasoning as every other bucket2/typefix capture
// this session: avoids the shared log buffer.
void gsLogFallthrough(struct GBA* gba, const uint32_t regs[17]) {
#ifndef GS_DIAGNOSTICS
	// Everything below only feeds diagnostic logs; in a clean build it would
	// just re-run a full 352-sample gsFastPredict per uncovered mixer call
	// (during exactly the frames that are already too slow) and discard it.
	(void) gba;
	(void) regs;
	return;
#else
	static int gsFallthroughLogCount = 0;
	if (gsFallthroughLogCount >= 3000 || !gba->memory.wram) {
		return;
	}
	uint32_t r4chan = regs[4];
	if (r4chan < 0x02000000 || r4chan + 64 > 0x02040000) {
		return;
	}
	const uint8_t* chan = (const uint8_t*) gba->memory.wram + (r4chan - 0x02000000);
	uint8_t type = chan[1];
	uint32_t frequency = 0, fw = 0;
	memcpy(&frequency, chan + 0x20, 4);
	memcpy(&fw, chan + 0x1C, 4);
	uint32_t step = regs[12] * frequency;
	int8_t ipByte = -99; // sentinel: not a type48 channel, or rom read failed
	if ((type & 0x40) && gba->memory.rom && regs[3] >= 0x08000000 &&
		regs[3] + 2 <= 0x08000000 + gba->memory.romSize) {
		ipByte = (int8_t)(((const uint8_t*) gba->memory.rom)[regs[3] - 0x08000000 + 1]);
	}
	++gsFallthroughLogCount;
	// Re-derive WHY gsFastPredict itself would decline this call, so
	// fallthrough.log directly shows the reason instead of needing a
	// separate guess-and-check capture. Cheap (no instruction stepping).
	static int32_t gsFallthroughScratchAcc[GS_SHADOW_SAMPLES];
	int fpReason = -1;
	gsFastPredict(gba, regs, gsFallthroughScratchAcc, 0x07, NULL, NULL, &fpReason, false);
	// Keeps hle_jump_stats.log updating live instead of only at exit. Both
	// this and the per-call write below cost real SD I/O, which visibly hurt
	// fps on hardware -- hence diagnostics-only.
	if (gsFallthroughLogCount % 20 == 0) {
		gsShadowDump();
	}
	FILE* f = fopen("sdmc:/3ds/mgba/fallthrough.log", "a");
	if (f) {
		fprintf(f, "#%d chan=%X type=%02X freq=%X step=%X fw=%X ipByte=%d count=%X ptr=%X fpReason=%d\n",
			gsFallthroughLogCount, r4chan, type, frequency, step, fw, ipByte, regs[2], regs[3], fpReason);
		fclose(f);
	}
#endif
}

#ifdef GS_DIAGNOSTICS
// Called DIRECTLY from gsEntryWatch, for EVERY call of the whole session --
// deliberately NOT gated behind GS_SHADOW_MAX (unlike the rest of
// gsShadowPredict/gsShadowRun, which only samples the first 64 calls for
// diagnostics). That gap is exactly why the real jump, once enabled,
// produced audibly wrong results despite the shadow-validator reporting
// 100% clean: the validator had only ever actually checked the first 64
// calls of each session, while the real jump (with no such limit) applied
// itself to every eligible call all session long -- so it hit real cases
// the validator never saw. This function must stay cheap enough to run
// unconditionally: it only calls gsComputeEligibility + gsFastPredict
// (neither steps real instructions), never gsShadowRun. Since
// gsComputeEligibility already independently confirms the real routine
// would take the landmarks=05 path, it's passed straight through to
// gsFastPredict here rather than requiring the (expensive) real landmarks
// value from gsShadowRun. Safe to call even with gsHleJumpEnabled off,
// since it only reads.
void gsJumpValidationPrepare(struct GBA* gba, const uint32_t regs[17]) {
	gsJumpValidationPending = false;
	if (!gsComputeEligibility(gba, regs, NULL)) {
		return;
	}
	int32_t accUnused[GS_SHADOW_SAMPLES];
	uint32_t finalPhase, finalRomPos;
	bool wasWanted = gsFastDebugWanted;
	gsFastDebugWanted = false; // this is a throwaway call -- don't disturb/double the real debug logging
	bool ok = gsFastPredict(gba, regs, accUnused, 0x05, &finalPhase, &finalRomPos, NULL, false);
	gsFastDebugWanted = wasWanted;
	if (!ok) {
		return;
	}
	uint32_t r4chan = regs[4];
	if (!gba->memory.wram || r4chan < 0x02000000 || r4chan + 64 > 0x02040000) {
		return;
	}
	const uint8_t* chan = (const uint8_t*) gba->memory.wram + (r4chan - 0x02000000);
	// Hypothesis being tested (see STATUS.md "Critical finding..."): count
	// isn't restored unchanged after all -- it's decremented by the number
	// of ROM bytes actually consumed (fetched) while mixing this call's
	// 352 samples, i.e. by exactly how far the ROM pointer advanced.
	// finalRomPos is already (romPos after the loop) - 1 (see
	// gsFastPredict's own comment); regs[3] is the ROM pointer at entry.
	uint32_t numFetches = finalRomPos - regs[3];
	// REVISED (status&0x10 theory was wrong -- see STATUS.md): re-running
	// full-session validation after excluding type&0x48 showed the SAME
	// status value (e.g. 0x51) on different channels needing opposite
	// treatment -- one channel always needed the extra -352, another with
	// the identical status byte never did. What actually distinguishes them
	// is the channel's own pitch bucket, the exact same 3-way split
	// gsComputeEligibility computes (just against the *previous* channel's
	// cached value there) -- channels whose own step falls in the MIDDLE
	// bucket (0x800000 <= step < 0x1000000, landing at 0x30008EC) need the
	// extra GS_SHADOW_SAMPLES subtracted; the low bucket (step < 0x800000,
	// 0x30008D4) does not. Confirmed exact across ~20 real calls for each
	// case. High bucket (step >= 0x1000000, 0x3000904): FIXED -- see
	// gsTryRealJump's matching comment. Needs 2*GS_SHADOW_SAMPLES, confirmed
	// via 31 real mismatches (jumpval_mismatch.log) all showing count off
	// by exactly 2*352 for high-frequency channels, fw/ptr exact.
	uint32_t ownFrequency;
	memcpy(&ownFrequency, chan + 0x20, 4);
	uint32_t ownStep = regs[12] * ownFrequency;
	bool ownPl1 = ((int32_t) (ownStep - 0x800000u)) >= 0;
	bool ownPl2 = ((int32_t) (ownStep - 0x1000000u)) >= 0;
	uint32_t extraDecrement = !ownPl1 ? 0 : (!ownPl2 ? GS_SHADOW_SAMPLES : 2 * GS_SHADOW_SAMPLES);
	gsJumpValidationChan = r4chan;
	gsJumpValidationPredictedFw = finalPhase;
	gsJumpValidationPredictedCount = regs[2] - numFetches - extraDecrement;
	// Empirically, real currentPointer written back == regs[3] (the ROM
	// pointer at entry), i.e. it does NOT end up advanced to finalRomPos
	// as the disassembly's `sub r3,r3,#1` suggested -- confirmed exact
	// across multiple real calls (real always equalled pred-numFetches,
	// i.e. exactly regs[3]). Not yet understood why; see STATUS.md.
	gsJumpValidationPredictedPtr = finalRomPos + extraDecrement; // CORRECTED 2026-10-21: advances by what count drops; the old "== regs[3]" came from checking before the store, see video.c
	gsJumpValidationNumFetches = numFetches;
	gsJumpValidationPending = true;
	static int gsJumpValidationPrepareLogCount = 0;
	if (gsJumpValidationPrepareLogCount < 16) {
		++gsJumpValidationPrepareLogCount;
		gsShadowLogf("jumpValPrepare #%d: chan=%X count=%08X numFetches=%u countPred=%08X r8=%X",
			gsJumpValidationPrepareLogCount, r4chan, regs[2], numFetches, gsJumpValidationPredictedCount, regs[8]);
	}
}

// Called from video.c at the real routine's 0x3000AD4 (right after it
// finishes writing all 3 channel struct fields on its own, right before
// switching to Thumb) -- compares what it actually wrote against what
// gsJumpValidationPrepare predicted earlier for this same call.
void gsJumpValidationCheck(struct GBA* gba) {
	if (!gsJumpValidationPending) {
		return;
	}
	gsJumpValidationPending = false;
	if (!gba->memory.wram) {
		return;
	}
	const uint8_t* chan = (const uint8_t*) gba->memory.wram + (gsJumpValidationChan - 0x02000000);
	uint32_t realFw, realCount, realPtr;
	memcpy(&realFw, chan + 0x1C, 4);
	memcpy(&realCount, chan + 0x18, 4);
	memcpy(&realPtr, chan + 0x28, 4);
	static int gsJumpValidationCheckLogCount = 0;
	if (gsJumpValidationCheckLogCount < 16) {
		++gsJumpValidationCheckLogCount;
		gsShadowLogf("jumpValCheck #%d: chan=%X realCount=%08X", gsJumpValidationCheckLogCount, gsJumpValidationChan,
			realCount);
	}
	if (realFw == gsJumpValidationPredictedFw && realCount == gsJumpValidationPredictedCount &&
		realPtr == gsJumpValidationPredictedPtr) {
		++gsJumpValidationMatchCount;
	} else {
		++gsJumpValidationMismatchCount;
		uint8_t statusFlags = chan[0];
		uint8_t typeByte = chan[1];
		static int gsJumpValidationMismatchLogCount = 0;
		if (gsJumpValidationMismatchLogCount < 40) {
			++gsJumpValidationMismatchLogCount;
			gsShadowLogf("JUMP VALIDATION MISMATCH: chan=%X status=%X type=%X fw pred=%08X real=%08X | count "
				"pred=%08X real=%08X | ptr pred=%08X real=%08X | numFetches=%u",
				gsJumpValidationChan, statusFlags, typeByte, gsJumpValidationPredictedFw, realFw,
				gsJumpValidationPredictedCount, realCount, gsJumpValidationPredictedPtr, realPtr,
				gsJumpValidationNumFetches);
			// Direct file write (bypasses the shared text-log buffer, which
			// filled with unrelated entries before this got a turn every
			// prior time this session) -- audio-quality investigation: this
			// is the landmarks=05 path, already live in production whenever
			// gsHleJumpEnabled is on, so a real mismatch here is a genuine
			// wrong-audio-write candidate for the "sounds bad with many
			// simultaneous channels" report.
			FILE* jv = fopen("sdmc:/3ds/mgba/jumpval_mismatch.log", "a");
			if (jv) {
				uint32_t freqField;
				memcpy(&freqField, chan + 0x20, 4);
				fprintf(jv,
					"chan=%X status=%02X type=%02X freq=%X | fw pred=%08X real=%08X | count pred=%08X real=%08X | "
					"ptr pred=%08X real=%08X | numFetches=%u\n",
					gsJumpValidationChan, statusFlags, typeByte, freqField, gsJumpValidationPredictedFw, realFw,
					gsJumpValidationPredictedCount, realCount, gsJumpValidationPredictedPtr, realPtr,
					gsJumpValidationNumFetches);
				fclose(jv);
			}
		}
	}
}

// Bucket-1 (landmarks=07, 0x800000<=step<0x1000000) counterpart of
// gsJumpValidationPrepare/Check above -- same idea (predict at entry,
// compare against what the real routine actually wrote at its own 0x3000AD4
// just before the Thumb switch), using gsSynthBucket1PredictV2's own
// write-back outputs. Entirely shadow-only: never writes real memory, never
// redirects the CPU. The `count` formula is a hypothesis carried over from
// gsJumpValidationPrepare's own already-confirmed finding for THIS exact
// bucket (`extraDecrement = GS_SHADOW_SAMPLES` for a channel landing at
// 0x30008EC) -- reused here, not re-derived, since it's the same channel
// state regardless of which code path (landmarks=05 cache-hit or 07
// cache-miss) happened to compute it. Needs its own real confirmation
// before being trusted, same as everything else in this file.
void gsJumpValidationPrepareBucket1(struct GBA* gba, const uint32_t regs[17]) {
	gsJumpValidationPendingBucket1 = false;
	// Same type&0x48 exclusion as gsTryRealJumpBucket1, so this only judges
	// calls the real jump would actually take.
	if (!gba->memory.wram || regs[4] < 0x02000000 || regs[4] + 64 > 0x02040000
	    || (((const uint8_t*) gba->memory.wram)[regs[4] - 0x02000000 + 1] & 0x48)) {
		return;
	}
	int32_t accUnusedBk1[GS_SHADOW_SAMPLES];
	uint32_t finalPhase, finalRomPos;
	if (!gsSynthBucket1PredictV2(gba, regs, accUnusedBk1, NULL, &finalPhase, &finalRomPos)) {
		return;
	}
	uint32_t r4chan = regs[4];
	if (!gba->memory.wram || r4chan < 0x02000000 || r4chan + 64 > 0x02040000) {
		return;
	}
	uint32_t numFetches = finalRomPos - regs[3];
	gsJumpValidationChanBucket1 = r4chan;
	gsJumpValidationPredictedFwBucket1 = finalPhase;
	gsJumpValidationEntryCountBucket1 = regs[2];
	gsJumpValidationNumFetchesBucket1 = numFetches;
	// CORRECTED (2026-10-17): first real session showed `fw` exact every
	// time, but `count` consistently real=pred+353 with the borrowed
	// extraDecrement=GS_SHADOW_SAMPLES formula -- that correction belongs to
	// a DIFFERENT scenario (a landmarks=05 call whose channel happens to be
	// bucket-1, i.e. the PREVIOUS cache owner's bucket affecting THIS call's
	// count math) and doesn't apply when the channel itself is the one that
	// took landmarks=07. Real formula, confirmed across multiple real calls:
	// simply entryCount - numFetches + 1 (the "+1" not yet understood
	// mechanically, same evidence-over-explanation standard as elsewhere).
	// EXCLUSION (2026-10-17): the "+1" formula above only holds when
	// entryCount >= numFetches. When it's smaller (the note is within 352
	// samples of ending or looping this call), real `count` instead comes
	// back as some other positive value entirely -- the sample-loop/restart
	// case this whole project has consistently left unmodeled everywhere
	// else too (the main loop's own "early-exit path" eligibility check
	// exists for exactly this reason). Mirror that same exclusion here:
	// don't even attempt a count/write-back prediction for this case,
	// same as gsFastPredict's `r2count <= r0v` bailout.
	if (regs[2] < numFetches) {
		return;
	}
	gsJumpValidationPredictedCountBucket1 = regs[2] - numFetches + 1;
	gsJumpValidationPredictedPtrBucket1 = finalRomPos - 1;
	gsJumpValidationPendingBucket1 = true;
	static int gsJumpValidationPrepareBucket1LogCount = 0;
	if (gsJumpValidationPrepareBucket1LogCount < 16) {
		++gsJumpValidationPrepareBucket1LogCount;
		gsShadowLogf("jumpValPrepareBucket1 #%d: chan=%X count=%08X numFetches=%u countPred=%08X fwPred=%08X",
			gsJumpValidationPrepareBucket1LogCount, r4chan, regs[2], numFetches, gsJumpValidationPredictedCountBucket1,
			finalPhase);
	}
}

void gsJumpValidationCheckBucket1(struct GBA* gba) {
	if (!gsJumpValidationPendingBucket1) {
		return;
	}
	gsJumpValidationPendingBucket1 = false;
	if (!gba->memory.wram) {
		return;
	}
	const uint8_t* chan = (const uint8_t*) gba->memory.wram + (gsJumpValidationChanBucket1 - 0x02000000);
	uint32_t realFw, realCount, realPtr;
	memcpy(&realFw, chan + 0x1C, 4);
	memcpy(&realCount, chan + 0x18, 4);
	memcpy(&realPtr, chan + 0x28, 4);
	if (realFw == gsJumpValidationPredictedFwBucket1 && realCount == gsJumpValidationPredictedCountBucket1 &&
		realPtr == gsJumpValidationPredictedPtrBucket1) {
		++gsJumpValidationMatchCountBucket1;
	} else {
		++gsJumpValidationMismatchCountBucket1;
		static int gsJumpValidationMismatchBucket1LogCount = 0;
		if (gsJumpValidationMismatchBucket1LogCount < 40) {
			++gsJumpValidationMismatchBucket1LogCount;
			// Split across 2 short lines -- gsShadowLog's 160-char buffer was
			// silently truncating the `ptr` fields off the end of this when
			// it was a single long line.
			gsShadowLogf("B1JV MISMATCH: chan=%X entryCount=%X numFetches=%u fw p=%X r=%X", gsJumpValidationChanBucket1,
				gsJumpValidationEntryCountBucket1, gsJumpValidationNumFetchesBucket1, gsJumpValidationPredictedFwBucket1,
				realFw);
			gsShadowLogf("  count p=%X r=%X | ptr p=%X r=%X", gsJumpValidationPredictedCountBucket1, realCount,
				gsJumpValidationPredictedPtrBucket1, realPtr);
		}
	}
}

// Bucket-2 (step>=0x1000000, high pitch) counterpart of
// gsJumpValidationPrepare/CheckBucket1 above, same idea and same starting
// hypothesis for count/ptr (entryCount - numFetches + 1, ptr unchanged) --
// carried over from bucket 1 since both share the same shared-prologue
// entry/exit mechanics, NOT yet independently confirmed for bucket 2.
// Entirely shadow-only: never writes real memory, never redirects the CPU.
void gsJumpValidationPrepareBucket2(struct GBA* gba, const uint32_t regs[17]) {
	gsJumpValidationPendingBucket2 = false;
	// Same type&0x48 exclusion as gsTryRealJumpBucket2.
	if (!gba->memory.wram || regs[4] < 0x02000000 || regs[4] + 64 > 0x02040000
	    || (((const uint8_t*) gba->memory.wram)[regs[4] - 0x02000000 + 1] & 0x48)) {
		return;
	}
	int32_t accUnusedBk2[GS_SHADOW_SAMPLES];
	uint32_t finalPhase, finalRomPos;
	if (!gsSynthBucket2PredictV2(gba, regs, accUnusedBk2, NULL, &finalPhase, &finalRomPos)) {
		return;
	}
	uint32_t r4chan = regs[4];
	if (!gba->memory.wram || r4chan < 0x02000000 || r4chan + 64 > 0x02040000) {
		return;
	}
	uint32_t numFetches = finalRomPos - regs[3];
	gsJumpValidationChanBucket2 = r4chan;
	gsJumpValidationPredictedFwBucket2 = finalPhase;
	gsJumpValidationEntryCountBucket2 = regs[2];
	gsJumpValidationNumFetchesBucket2 = numFetches;
	// Same loop-restart exclusion as bucket 1 and every other path in this
	// file -- don't attempt a count/write-back prediction when the call
	// crosses a note-end/loop boundary within these 352 samples.
	if (regs[2] < numFetches) {
		return;
	}
	// CORRECTED (2026-10-17): real session showed fw and ptr exact every
	// time, but count consistently predicted = real + 1 with bucket 1's own
	// "+1" formula -- bucket 2's real formula has no such +1 (makes sense:
	// bucket 2's romPos fix this same session removed an analogous spurious
	// +1 from the per-sample fetch, so a clean `numFetches` without an extra
	// +1 here is consistent with that).
	gsJumpValidationPredictedCountBucket2 = regs[2] - numFetches;
	gsJumpValidationPredictedPtrBucket2 = finalRomPos;
	gsJumpValidationPendingBucket2 = true;
	static int gsJumpValidationPrepareBucket2LogCount = 0;
	if (gsJumpValidationPrepareBucket2LogCount < 16) {
		++gsJumpValidationPrepareBucket2LogCount;
		gsShadowLogf("jumpValPrepareBucket2 #%d: chan=%X count=%08X numFetches=%u countPred=%08X fwPred=%08X",
			gsJumpValidationPrepareBucket2LogCount, r4chan, regs[2], numFetches,
			gsJumpValidationPredictedCountBucket2, finalPhase);
	}
}

void gsJumpValidationCheckBucket2(struct GBA* gba) {
	if (!gsJumpValidationPendingBucket2) {
		return;
	}
	gsJumpValidationPendingBucket2 = false;
	if (!gba->memory.wram) {
		return;
	}
	const uint8_t* chan = (const uint8_t*) gba->memory.wram + (gsJumpValidationChanBucket2 - 0x02000000);
	uint32_t realFw, realCount, realPtr;
	memcpy(&realFw, chan + 0x1C, 4);
	memcpy(&realCount, chan + 0x18, 4);
	memcpy(&realPtr, chan + 0x28, 4);
	if (realFw == gsJumpValidationPredictedFwBucket2 && realCount == gsJumpValidationPredictedCountBucket2 &&
		realPtr == gsJumpValidationPredictedPtrBucket2) {
		++gsJumpValidationMatchCountBucket2;
	} else {
		++gsJumpValidationMismatchCountBucket2;
		static int gsJumpValidationMismatchBucket2LogCount = 0;
		if (gsJumpValidationMismatchBucket2LogCount < 40) {
			++gsJumpValidationMismatchBucket2LogCount;
			gsShadowLogf("B2JV MISMATCH: chan=%X entryCount=%X numFetches=%u fw p=%X r=%X",
				gsJumpValidationChanBucket2, gsJumpValidationEntryCountBucket2, gsJumpValidationNumFetchesBucket2,
				gsJumpValidationPredictedFwBucket2, realFw);
			gsShadowLogf("  count p=%X r=%X | ptr p=%X r=%X", gsJumpValidationPredictedCountBucket2, realCount,
				gsJumpValidationPredictedPtrBucket2, realPtr);
		}
	}
}

// Bucket-0 (step<0x800000, low/normal pitch) landmarks=07 (cache-miss)
// counterpart of gsJumpValidation*Bucket1/2 above. Different from those two:
// reuses gsFastPredict directly (same math gsTryRealJump's landmarks=05
// path already uses and has long had confirmed, bucket-agnostic write-back
// formula for) instead of a bespoke synth function, since bucket 0's
// cache-miss execution is believed to run the exact same shared code as its
// cache-hit case (see gsFastPredict's own "EXPERIMENT" comment) -- this is
// what's actually being tested here. landmarks is passed as a literal 0x07
// (not the real observed value) deliberately, mirroring how
// gsTryRealJump/gsJumpValidationPrepare pass a literal 0x05: gsFastPredict's
// own bucket-selection logic only branches on `landmarks==0x07 &&
// step>=0x800000`, so for a genuinely-low-bucket step this literal has no
// effect on which formula runs, only on the early landmarks-gate check.
// Entirely shadow-only: never writes real memory, never redirects the CPU.
static int gsB0PrepDecline[8] = {0};
void gsJumpValidationPrepareBucket0(struct GBA* gba, const uint32_t regs[17]) {
	gsJumpValidationPendingBucket0 = false;
	uint32_t r4chan = regs[4];
	if (!gba->memory.wram || r4chan < 0x02000000 || r4chan + 64 > 0x02040000) {
		++gsB0PrepDecline[1];
		return;
	}
	const uint8_t* chanTypeCheck = (const uint8_t*) gba->memory.wram + (r4chan - 0x02000000);
	if (chanTypeCheck[1] & 0x48) { // type&0x40 (loop) or type&0x08 (TypeFix) -- not this path
		++gsB0PrepDecline[2];
		return;
	}
	uint32_t frequency;
	memcpy(&frequency, chanTypeCheck + 0x20, 4);
	uint32_t step = regs[12] * frequency;
	if (((int32_t) (step - 0x800000u)) >= 0) { // not actually bucket 0
		++gsB0PrepDecline[3];
		return;
	}
	int32_t accUnusedBk0[GS_SHADOW_SAMPLES];
	uint32_t finalPhase, finalRomPos;
	int fpR = 0;
	if (!gsFastPredict(gba, regs, accUnusedBk0, 0x07, &finalPhase, &finalRomPos, &fpR, false)) {
		++gsB0PrepDecline[4];
		static int gsB0FpReasonCount[9] = {0};
		if (fpR >= 0 && fpR < 9) { ++gsB0FpReasonCount[fpR]; }
		static int gsB0DeclineLogCount = 0;
		if (gsB0DeclineLogCount < 20) {
			++gsB0DeclineLogCount;
			gsShadowLogf("B0 PREP DECLINE #%d: fpReason=%d chan=%X step=%X r2=%X r8=%X", gsB0DeclineLogCount, fpR,
				r4chan, step, regs[2], regs[8]);
		}
		return;
	}
	uint32_t numFetches = finalRomPos - regs[3];
	gsJumpValidationChanBucket0 = r4chan;
	gsJumpValidationPredictedFwBucket0 = finalPhase;
	// Bucket-agnostic formula, confirmed and already live in production via
	// gsTryRealJump's own landmarks=05 path -- bucket 0 uses extraDecrement=0.
	gsJumpValidationPredictedCountBucket0 = regs[2] - numFetches;
	gsJumpValidationPredictedPtrBucket0 = finalRomPos;
	gsJumpValidationPendingBucket0 = true;
	static int gsJumpValidationPrepareBucket0LogCount = 0;
	if (gsJumpValidationPrepareBucket0LogCount < 16) {
		++gsJumpValidationPrepareBucket0LogCount;
		gsShadowLogf("jumpValPrepareBucket0 #%d: chan=%X count=%08X numFetches=%u countPred=%08X fwPred=%08X",
			gsJumpValidationPrepareBucket0LogCount, r4chan, regs[2], numFetches,
			gsJumpValidationPredictedCountBucket0, finalPhase);
	}
}

// Early-exit/loop-restart path (2026-10-17, see STATUS.md): the MIXER
// formula is confirmed identical to the normal case (gsFastPredict with
// allowEarlyExit=true, no other change needed -- see the real-ground-truth
// comparison that found this). Write-back is NOT yet known -- entryCount is
// typically far smaller than numFetches here, so the normal
// "entryCount - numFetches" formula would go deeply negative, almost
// certainly wrong. This Prepare/Check pair doesn't guess a formula yet, it
// just logs predicted fw (the one part already shared with the normal
// case) alongside the REAL post-call fw/count/ptr unconditionally, so the
// real formula can be derived by hand from real data, same discipline as
// every other path in this file.
void gsJumpValidationPrepareEarlyExit(struct GBA* gba, const uint32_t regs[17]) {
	gsJumpValidationPendingEarlyExit = false;
	uint32_t r4chan = regs[4];
	if (!gba->memory.wram || r4chan < 0x02000000 || r4chan + 64 > 0x02040000) {
		return;
	}
	const uint8_t* chanTypeCheck = (const uint8_t*) gba->memory.wram + (r4chan - 0x02000000);
	if (chanTypeCheck[1] & 0x48) {
		return;
	}
	int32_t accUnused[GS_SHADOW_SAMPLES];
	uint32_t finalPhase, finalRomPos;
	int fpR = 0;
	// allowEarlyExit=true AND must genuinely be the early-exit case (not
	// just any normal call) -- re-derive the same r2count<=r0v condition to
	// confirm, otherwise this would also fire (redundantly) for every
	// ordinary call gsJumpValidationPrepare/PrepareBucket0 already cover.
	uint32_t frequency;
	memcpy(&frequency, chanTypeCheck + 0x20, 4);
	uint32_t step = regs[12] * frequency;
	uint32_t fw;
	memcpy(&fw, chanTypeCheck + 0x1C, 4);
	uint64_t prod = (uint64_t) step * (uint64_t) regs[8] + (uint64_t) fw;
	uint32_t r0v = ((uint32_t) prod >> 23) | ((uint32_t) (prod >> 32) << 9);
	if (regs[2] > r0v) { // not the early-exit case -- leave it to the other paths
		return;
	}
	if (!gsFastPredict(gba, regs, accUnused, 0x07, &finalPhase, &finalRomPos, &fpR, true)) {
		return;
	}
	gsJumpValidationChanEarlyExit = r4chan;
	gsJumpValidationEntryCountEarlyExit = regs[2];
	gsJumpValidationEntryPtrEarlyExit = regs[3];
	gsJumpValidationPredictedFwEarlyExit = finalPhase;
	gsJumpValidationNumFetchesEarlyExit = finalRomPos - regs[3];
	gsJumpValidationR0vEarlyExit = r0v;
	gsJumpValidationPendingEarlyExit = true;
}

void gsJumpValidationCheckEarlyExit(struct GBA* gba) {
	if (!gsJumpValidationPendingEarlyExit) {
		return;
	}
	gsJumpValidationPendingEarlyExit = false;
	if (!gba->memory.wram) {
		return;
	}
	const uint8_t* chan = (const uint8_t*) gba->memory.wram + (gsJumpValidationChanEarlyExit - 0x02000000);
	uint32_t realFw, realCount, realPtr;
	memcpy(&realFw, chan + 0x1C, 4);
	memcpy(&realCount, chan + 0x18, 4);
	memcpy(&realPtr, chan + 0x28, 4);
	static int gsEarlyExitWBLogCount = 0;
	if (gsEarlyExitWBLogCount < 30) {
		++gsEarlyExitWBLogCount;
		FILE* f = fopen("sdmc:/3ds/mgba/earlyexit_writeback.log", "a");
		if (f) {
			fprintf(f,
				"#%d chan=%X entryCount=%X entryPtr=%X numFetches=%u r0v=%X | fw pred=%X real=%X %s | realCount=%X "
				"realPtr=%X\n",
				gsEarlyExitWBLogCount, gsJumpValidationChanEarlyExit, gsJumpValidationEntryCountEarlyExit,
				gsJumpValidationEntryPtrEarlyExit, gsJumpValidationNumFetchesEarlyExit,
				gsJumpValidationR0vEarlyExit, gsJumpValidationPredictedFwEarlyExit, realFw,
				gsJumpValidationPredictedFwEarlyExit == realFw ? "MATCH" : "DIFFER", realCount, realPtr);
			// Full 64-byte channel struct dump -- hunting for where the
			// per-note "loop length" L lives (confirmed empirically:
			// realCount == ((entryCount-numFetches) mod L), with L==0
			// remainder mapping to L itself, but the SOURCE of L is still
			// unknown -- not r0v/numFetches, which are much larger).
			fprintf(f, "  chan bytes:");
			int ci;
			for (ci = 0; ci < 64; ++ci) {
				fprintf(f, " %02X", chan[ci]);
			}
			fprintf(f, "\n");
			// offset+0x24 looks like a candidate "loop start" ROM pointer
			// (stays constant across calls, ~16 bytes before currentPointer
			// at offset+0x28, which DOES advance/wrap) -- dump ROM bytes
			// around it looking for a stored loop-length header.
			uint32_t loopStartPtr;
			memcpy(&loopStartPtr, chan + 0x24, 4);
			fprintf(f, "  loopStartPtr=%X romBytes[-64..+8]:", loopStartPtr);
			if (gba->memory.rom && loopStartPtr >= 0x08000040 &&
				loopStartPtr + 8 <= 0x08000000 + gba->memory.romSize) {
				const uint8_t* romNear = (const uint8_t*) gba->memory.rom + (loopStartPtr - 64 - 0x08000000);
				int ri;
				for (ri = 0; ri < 72; ++ri) {
					fprintf(f, " %02X", romNear[ri]);
				}
			} else {
				fprintf(f, " (out of bounds)");
			}
			fprintf(f, "\n");
			// chan+0x2C looked like an EWRAM pointer (likely the owning
			// track/parent struct) -- dump what it points to, L might be
			// cached there instead of in the SoundChannel struct itself.
			uint32_t parentPtr;
			memcpy(&parentPtr, chan + 0x2C, 4);
			fprintf(f, "  parentPtr=%X bytes:", parentPtr);
			if (parentPtr >= 0x02000000 && parentPtr + 48 <= 0x02040000) {
				const uint8_t* parentBytes = (const uint8_t*) gba->memory.wram + (parentPtr - 0x02000000);
				int pi;
				for (pi = 0; pi < 48; ++pi) {
					fprintf(f, " %02X", parentBytes[pi]);
				}
			} else {
				fprintf(f, " (out of bounds)");
			}
			fprintf(f, "\n");
			fclose(f);
		}
	}
	// Single-call validation of the LEARNED L cache (2026-10-17): unlike the
	// live cross-call check inside gsTryRealJumpEarlyExit (which assumes no
	// intermediate call was missed between two observations -- frequently
	// false, since that whole chain only runs on slow frames, producing a
	// lot of false "mismatches" that don't actually indicate a wrong L),
	// this compares a SINGLE call's own entryCount/numFetches/realCount
	// against the cached L for its loopStartPtr -- no cross-call continuity
	// assumption needed, so a mismatch here means the LEARNED L is actually
	// wrong for this note, not just that a frame got skipped.
	uint32_t loopStartPtrLCheck;
	memcpy(&loopStartPtrLCheck, chan + 0x24, 4);
	struct GsLCacheEntry* lcEnt = gsLCacheFind(loopStartPtrLCheck);
	if (lcEnt && lcEnt->confirmedLocked) {
		int64_t remCheck = ((int64_t) gsJumpValidationEntryCountEarlyExit - (int64_t) gsJumpValidationNumFetchesEarlyExit) %
			(int64_t) lcEnt->confirmedL;
		if (remCheck < 0) { remCheck += lcEnt->confirmedL; }
		if (remCheck == 0) { remCheck = lcEnt->confirmedL; }
		static int gsLCacheSingleMatchCount = 0;
		static int gsLCacheSingleMismatchCount = 0;
		if ((uint32_t) remCheck == realCount) {
			++gsLCacheSingleMatchCount;
		} else {
			++gsLCacheSingleMismatchCount;
			static int gsLCacheSingleMismatchLogCount = 0;
			if (gsLCacheSingleMismatchLogCount < 50) {
				++gsLCacheSingleMismatchLogCount;
				FILE* sf = fopen("sdmc:/3ds/mgba/lcache_single_check.log", "a");
				if (sf) {
					fprintf(sf,
						"MISMATCH loopStartPtr=%X L=%u entryCount=%X numFetches=%u pred=%u real=%X "
						"(match=%d mismatch=%d)\n",
						loopStartPtrLCheck, lcEnt->confirmedL, gsJumpValidationEntryCountEarlyExit,
						gsJumpValidationNumFetchesEarlyExit, (uint32_t) remCheck, realCount, gsLCacheSingleMatchCount,
						gsLCacheSingleMismatchCount);
					fclose(sf);
				}
			}
		}
		if ((gsLCacheSingleMatchCount + gsLCacheSingleMismatchCount) % 25 == 0) {
			FILE* sf = fopen("sdmc:/3ds/mgba/lcache_single_check.log", "a");
			if (sf) {
				fprintf(sf, "tally match=%d mismatch=%d\n", gsLCacheSingleMatchCount, gsLCacheSingleMismatchCount);
				fclose(sf);
			}
		}
	}
}

void gsJumpValidationCheckBucket0(struct GBA* gba) {
	if (!gsJumpValidationPendingBucket0) {
		return;
	}
	gsJumpValidationPendingBucket0 = false;
	if (!gba->memory.wram) {
		return;
	}
	const uint8_t* chan = (const uint8_t*) gba->memory.wram + (gsJumpValidationChanBucket0 - 0x02000000);
	uint32_t realFw, realCount, realPtr;
	memcpy(&realFw, chan + 0x1C, 4);
	memcpy(&realCount, chan + 0x18, 4);
	memcpy(&realPtr, chan + 0x28, 4);
	if (realFw == gsJumpValidationPredictedFwBucket0 && realCount == gsJumpValidationPredictedCountBucket0 &&
		realPtr == gsJumpValidationPredictedPtrBucket0) {
		++gsJumpValidationMatchCountBucket0;
	} else {
		++gsJumpValidationMismatchCountBucket0;
		static int gsJumpValidationMismatchBucket0LogCount = 0;
		if (gsJumpValidationMismatchBucket0LogCount < 40) {
			++gsJumpValidationMismatchBucket0LogCount;
			gsShadowLogf("B0JV MISMATCH: chan=%X fw p=%X r=%X", gsJumpValidationChanBucket0,
				gsJumpValidationPredictedFwBucket0, realFw);
			gsShadowLogf("  count p=%X r=%X | ptr p=%X r=%X", gsJumpValidationPredictedCountBucket0, realCount,
				gsJumpValidationPredictedPtrBucket0, realPtr);
		}
	}
}

// Real-CPU capture (not a gsShadowRun re-simulation, which never reaches
// this far for type&0x08 channels -- see STATUS.md) of r11(fp) right after
// the shared prologue computes it, called from gsMultiWatch at pc==0x3000764
// during real gameplay. Filters internally to type&0x08 channels (the ONLY
// thing we still need direct register evidence for -- the TypeFix mixer
// formula's fp*2 question).
void gsCaptureTypeFixFp(struct GBA* gba, struct ARMCore* cpu) {
	static int gsTypeFixFpRealLogCount = 0;
	if (gsTypeFixFpRealLogCount >= 10 || !gba->memory.wram) {
		return;
	}
	uint32_t r4chan = (uint32_t) cpu->gprs[4];
	if (r4chan < 0x02000000 || r4chan + 64 > 0x02040000) {
		return;
	}
	const uint8_t* chan = (const uint8_t*) gba->memory.wram + (r4chan - 0x02000000);
	if (!(chan[1] & 0x08)) {
		return;
	}
	++gsTypeFixFpRealLogCount;
	gsShadowLogf("REAL TYPEFIX-FP #%d: chan=%X real_r11(fp)=%X", gsTypeFixFpRealLogCount, r4chan,
		(uint32_t) cpu->gprs[11]);
}

// Real-CPU capture of r4(step)/r7(phase)/fp(r11) right at the top of the
// shared execution slot's bucket-specific loop (0x3000824 -- "mul r9,r7,ip",
// about to execute, nothing touched yet), to settle whether bucket 2's
// `add r7,r7,r4` step is the raw `r12divfreq*frequency` product or has the
// same `|0xFF800000` bucket-1 treatment -- the byteOffset=511 bug (fixed
// 2026-10-17) proved the OR is wrong, but match rate is still bad after
// removing it (s0 always correct, error starts at s1 and grows), so the
// step value itself still needs direct confirmation. This address is shared
// by whichever bucket's template is currently blitted in, so it fires for
// EVERY call regardless of bucket -- filtered here to only log when r4
// looks like a plausible bucket-2 step (>=0x1000000), same definition as
// gsSynthBucket2PredictV2's own eligibility check.
void gsCaptureBucket2Step(struct GBA* gba, struct ARMCore* cpu) {
	static int gsBucket2StepRealLogCount = 0;
	if (gsBucket2StepRealLogCount >= 80 || !gba->memory.iwram) {
		return;
	}
	// 0x3000824 is the SHARED execution slot -- whichever bucket's template
	// is currently blitted in occupies it, so an `r4>=0x1000000` filter alone
	// isn't enough (any bucket's leftover r4 can look "big" by coincidence).
	// Verify the actual opcode there really is bucket 2's own
	// `mul r9,r7,ip` (0xE0090C97) before trusting this as a real bucket-2
	// sample -- first attempt at this probe logged values that didn't match
	// the real romPos advance rate at all, exactly the symptom of capturing
	// a different bucket's irrelevant register state.
	uint32_t opcode;
	memcpy(&opcode, (const uint8_t*) gba->memory.iwram + 0x824, 4);
	if (opcode != 0xE0090C97) {
		return;
	}
	uint32_t r4step = (uint32_t) cpu->gprs[4];
	++gsBucket2StepRealLogCount;
	FILE* sf = fopen("sdmc:/3ds/mgba/bucket2_step.log", "a");
	if (sf) {
		fprintf(sf, "#%d: r4(step)=%X r7(phase)=%X r11(fp)=%X r3(ptr)=%X r12(ip/delta)=%X\n",
			gsBucket2StepRealLogCount, r4step, (uint32_t) cpu->gprs[7], (uint32_t) cpu->gprs[11],
			(uint32_t) cpu->gprs[3], (uint32_t) cpu->gprs[12]);
		fclose(sf);
	}
}

// Direct real-CPU capture of `ip` right at pc==0x3000838 ("ldrsb r6,[r3,ip]!"
// about to execute) -- the computed-byteOffset theory (newphase>>23) gave a
// huge mismatch against the observed real r3 advance (predicted ~1533 bytes
// over 4 samples, real ptr only advanced by ~2), so read the ACTUAL register
// mGBA's interpreter is about to use as the address offset, instead of
// re-deriving it. No opcode check needed here -- this exact address only
// ever holds bucket 2's own instruction regardless of which template is
// active elsewhere in the shared slot, same logic as the other probes.
// `tag` identifies which candidate PC offset triggered this (0x838 literal,
// +4, or +8 from it) -- testing all 3 in one build since the real ip values
// captured at the literal address looked like a stale "delta" (small
// signed, ~half matching r7>>23 and half not), which is the exact symptom
// of a pc-vs-real-execution-point offset, not a formula bug. The opcode
// check always looks at the FIXED 0x838 ldrsb regardless of which trigger
// fired, since that's the instruction we're trying to catch the effect of.
void gsCaptureBucket2ByteOffset(struct GBA* gba, struct ARMCore* cpu, int tag) {
	static int gsBucket2ByteOffsetLogCount[3] = {0, 0, 0};
	if (gsBucket2ByteOffsetLogCount[tag] >= 8 || !gba->memory.iwram) {
		return;
	}
	uint32_t opcode;
	memcpy(&opcode, (const uint8_t*) gba->memory.iwram + 0x838, 4);
	if (opcode != 0xE1B360DC) { // ldrsb r6,[r3,ip]! -- confirms bucket 2's template is active here
		return;
	}
	++gsBucket2ByteOffsetLogCount[tag];
	// Dedicated file, NOT gsShadowLogf -- the shared 4000-message ring buffer
	// was confirmed exhausted by other instrumentation well before gameplay
	// even reaches this probe (log file capped at exactly 4000+header lines
	// every session), exactly the same issue already fixed for
	// bucket2_mismatch.log.
	FILE* bof = fopen("sdmc:/3ds/mgba/bucket2_byteoffset.log", "a");
	if (bof) {
		fprintf(bof, "tag=%d #%d: ip=%X r7=%X r3=%X\n", tag, gsBucket2ByteOffsetLogCount[tag],
			(uint32_t) cpu->gprs[12], (uint32_t) cpu->gprs[7], (uint32_t) cpu->gprs[3]);
		fclose(bof);
	}
}

// Captures the real r9 (the value `mlane` is about to multiply by fp) at
// each of the 4 unrolled positions in one group, plus r3/fp, to directly
// see the real per-position interpolated value instead of re-deriving it --
// every mechanical piece (step, byteOffset, freshness reset, fp) has been
// independently confirmed correct already, yet overall match rate is still
// bad, so this checks the one remaining untested link: r9 itself at the
// mlane instant.
void gsCaptureBucket2Group(struct GBA* gba, struct ARMCore* cpu, int pos) {
	static int gsBucket2GroupLogCount[4] = {0, 0, 0, 0};
	if (gsBucket2GroupLogCount[pos] >= 12 || !gba->memory.iwram) {
		return;
	}
	uint32_t opcode;
	memcpy(&opcode, (const uint8_t*) gba->memory.iwram + 0x824, 4);
	if (opcode != 0xE0090C97) { // confirms bucket 2's template is active
		return;
	}
	++gsBucket2GroupLogCount[pos];
	FILE* f = fopen("sdmc:/3ds/mgba/bucket2_group.log", "a");
	if (f) {
		fprintf(f, "pos=%d #%d: r9(interp)=%d r3=%X r7=%X fp=%X\n", pos, gsBucket2GroupLogCount[pos],
			(int32_t) cpu->gprs[9], (uint32_t) cpu->gprs[3], (uint32_t) cpu->gprs[7], (uint32_t) cpu->gprs[11]);
		fclose(f);
	}
}

// Direct real-CPU capture of r3 AFTER the first ldrsb's writeback (correct
// +4 timing: trigger at the instruction AFTER 0x3000838 to see its effect),
// to settle the exact romPos sequence without any manual byteOffset/+1
// prologue-offset arithmetic -- comparing mine_curByte against ROM bytes by
// hand kept producing contradictory "off by 1" conclusions depending on
// which assumption about the prologue's r3 advance was used, so just read
// r3 directly instead.
void gsCaptureBucket2R3Direct(struct GBA* gba, struct ARMCore* cpu, int tag) {
	static int gsBucket2R3DirectLogCount[2] = {0, 0};
	if (gsBucket2R3DirectLogCount[tag] >= 10 || !gba->memory.iwram) {
		return;
	}
	uint32_t opcode;
	memcpy(&opcode, (const uint8_t*) gba->memory.iwram + 0x824, 4);
	if (opcode != 0xE0090C97) {
		return;
	}
	++gsBucket2R3DirectLogCount[tag];
	FILE* f = fopen("sdmc:/3ds/mgba/bucket2_r3direct.log", "a");
	if (f) {
		fprintf(f, "tag=%d #%d: r3=%X r6(curByte)=%d\n", tag, gsBucket2R3DirectLogCount[tag],
			(uint32_t) cpu->gprs[3], (int32_t) (int8_t) cpu->gprs[6]);
		fclose(f);
	}
}

// TONEDATA_TYPE_FIX counterpart of gsJumpValidationPrepare/Check above.
// Entirely shadow-only: never writes real memory, never redirects the CPU.
void gsJumpValidationPrepareTypeFix(struct GBA* gba, const uint32_t regs[17]) {
	gsJumpValidationPendingTypeFix = false;
	uint32_t finalCount, finalPtr;
	int32_t predAcc[GS_SHADOW_SAMPLES];
	if (!gsSynthTypeFixPredict(gba, regs, predAcc, NULL, &finalCount, &finalPtr)) {
		return;
	}
	uint32_t r4chan = regs[4];
	const uint8_t* chan = (const uint8_t*) gba->memory.wram + (r4chan - 0x02000000);
	uint32_t fwNow;
	memcpy(&fwNow, chan + 0x1C, 4);
	gsJumpValidationChanTypeFix = r4chan;
	gsJumpValidationMixBaseTypeFix = regs[5];
	gsJumpValidationPredictedFwTypeFix = fwNow; // hypothesis: unchanged
	gsJumpValidationPredictedCountTypeFix = finalCount;
	gsJumpValidationPredictedPtrTypeFix = finalPtr;
	memcpy(gsJumpValidationPredictedAccTypeFix, predAcc, sizeof(predAcc));
	if (gba->memory.iwram) {
		memcpy(gsJumpValidationBeforeAccTypeFix, (const uint8_t*) gba->memory.iwram + (regs[5] - 0x03000000),
			sizeof(gsJumpValidationBeforeAccTypeFix));
	}
	gsJumpValidationPendingTypeFix = true;
	static int gsJumpValidationPrepareTypeFixLogCount = 0;
	if (gsJumpValidationPrepareTypeFixLogCount < 16) {
		++gsJumpValidationPrepareTypeFixLogCount;
		gsShadowLogf("jumpValPrepareTypeFix #%d: chan=%X count=%X countPred=%X ptrPred=%X entryR11=%X",
			gsJumpValidationPrepareTypeFixLogCount, r4chan, regs[2], finalCount, finalPtr, regs[11]);
	}
}

void gsJumpValidationCheckTypeFix(struct GBA* gba) {
	if (!gsJumpValidationPendingTypeFix) {
		return;
	}
	gsJumpValidationPendingTypeFix = false;
	if (!gba->memory.wram || !gba->memory.iwram) {
		return;
	}
	const uint8_t* chan = (const uint8_t*) gba->memory.wram + (gsJumpValidationChanTypeFix - 0x02000000);
	uint32_t realFw, realCount, realPtr;
	memcpy(&realFw, chan + 0x1C, 4);
	memcpy(&realCount, chan + 0x18, 4);
	memcpy(&realPtr, chan + 0x28, 4);
	if (realFw == gsJumpValidationPredictedFwTypeFix && realCount == gsJumpValidationPredictedCountTypeFix &&
		realPtr == gsJumpValidationPredictedPtrTypeFix) {
		++gsJumpValidationMatchCountTypeFix;
	} else {
		++gsJumpValidationMismatchCountTypeFix;
		static int gsJVMismatchTypeFixLogCount = 0;
		if (gsJVMismatchTypeFixLogCount < 40) {
			++gsJVMismatchTypeFixLogCount;
			gsShadowLogf("TFJV MISMATCH: chan=%X fw p=%X r=%X", gsJumpValidationChanTypeFix,
				gsJumpValidationPredictedFwTypeFix, realFw);
			gsShadowLogf("  count p=%X r=%X | ptr p=%X r=%X", gsJumpValidationPredictedCountTypeFix, realCount,
				gsJumpValidationPredictedPtrTypeFix, realPtr);
		}
	}
	// Direct accumulator compare: real post-call mix buffer vs predicted.
	if (gsJumpValidationMixBaseTypeFix >= 0x03000000 &&
		gsJumpValidationMixBaseTypeFix + GS_SHADOW_SAMPLES * 4 <= 0x03008000) {
		int32_t realAcc[GS_SHADOW_SAMPLES];
		memcpy(realAcc, (const uint8_t*) gba->memory.iwram + (gsJumpValidationMixBaseTypeFix - 0x03000000),
			sizeof(realAcc));
		int mism = 0, firstBad = -1;
		int k;
		for (k = 0; k < GS_SHADOW_SAMPLES; ++k) {
			if (realAcc[k] != gsJumpValidationPredictedAccTypeFix[k]) {
				++mism;
				if (firstBad < 0) { firstBad = k; }
			}
		}
		if (mism == 0) {
			++gsJumpValidationAccMatchCountTypeFix;
		} else {
			++gsJumpValidationAccMismatchCountTypeFix;
			static int gsJVAccMismatchTypeFixLogCount = 0;
			if (gsJVAccMismatchTypeFixLogCount < 6) {
				++gsJVAccMismatchTypeFixLogCount;
				gsShadowLogf("TFJV ACC MISMATCH: chan=%X mism=%d/%d firstBad=%d", gsJumpValidationChanTypeFix, mism,
					GS_SHADOW_SAMPLES, firstBad);
				int kk;
				int kStart = firstBad >= 0 ? firstBad : 0;
				int kEnd = kStart + 8 > GS_SHADOW_SAMPLES ? GS_SHADOW_SAMPLES : kStart + 8;
				for (kk = kStart; kk < kEnd; ++kk) {
					int32_t myContrib = gsJumpValidationPredictedAccTypeFix[kk] - gsJumpValidationBeforeAccTypeFix[kk];
					int32_t realContrib = realAcc[kk] - gsJumpValidationBeforeAccTypeFix[kk];
					gsShadowLogf("  s%d: before=%X myContrib=%d realContrib=%d", kk,
						(uint32_t) gsJumpValidationBeforeAccTypeFix[kk], myContrib, realContrib);
				}
			}
		}
	}
}

// Block1 counterpart of gsJumpValidationPrepare/Check above -- same idea
// (predict at entry, compare against what the real routine actually wrote
// at its own 0x3000AD4 just before the Thumb switch), but for type&0x40
// ipByte==0 channels via gsSynthBlock1Predict's write-back outputs, instead
// of gsFastPredict's landmarks=05 ones. Entirely shadow-only: never calls
// gsTryRealJump-style memory writes, never redirects the CPU. Safe to call
// unconditionally every entry, same as gsJumpValidationPrepare (no
// instruction stepping, just a few memory reads + the Block1 formula).
void gsJumpValidationPrepareBlock1(struct GBA* gba, const uint32_t regs[17]) {
	gsJumpValidationPendingB1 = false;
	uint32_t r4chan = regs[4];
	// BUG FOUND (explains an initial batch of 0%-match sessions): unlike the
	// type40[] diagnostic's gsSynthBlock1Predict call (which only runs
	// inside gsComputeEligibility's "if (type & 0x40)" gate), this function
	// is called unconditionally every entry and gsSynthBlock1Predict itself
	// never checks the channel's type byte at all -- it only checks
	// ipByte==rom[1], a ROM data byte that can coincidentally be 0 for an
	// ordinary PCM/main-loop channel that never goes anywhere near Block1.
	// Without this check, such channels "succeed" a bogus Block1 prediction
	// that's then compared against fields the main loop wrote by a totally
	// different formula -- guaranteed mismatches that have nothing to do
	// with Block1's real write-back formulas, polluting the data.
	if (!gba->memory.wram || r4chan < 0x02000000 || r4chan + 64 > 0x02040000) {
		return;
	}
	const uint8_t* chanTypeCheck = (const uint8_t*) gba->memory.wram + (r4chan - 0x02000000);
	if (!(chanTypeCheck[1] & 0x40)) {
		return;
	}
	int32_t accUnusedB1[GS_SHADOW_SAMPLES];
	uint32_t finalPhase, finalCount, finalPtr, rawCount, byteCP3;
	bool ok = gsSynthBlock1Predict(gba, regs, accUnusedB1, NULL, &finalPhase, &finalCount, &finalPtr, &rawCount,
		&byteCP3);
	if (!ok) {
		return;
	}
	const uint8_t* chan = (const uint8_t*) gba->memory.wram + (r4chan - 0x02000000);
	uint32_t freq;
	memcpy(&freq, chan + 0x20, 4);
	gsJumpValidationChanB1 = r4chan;
	gsJumpValidationPredictedFwB1 = finalPhase;
	gsJumpValidationPredictedCountB1 = finalCount;
	gsJumpValidationPredictedPtrB1 = finalPtr;
	gsJumpValidationStatusAtPrepareB1 = chan[0];
	gsJumpValidationRawCountB1 = rawCount;
	gsJumpValidationByteCP3B1 = byteCP3;
	gsJumpValidationFreqB1 = freq;
	gsJumpValidationEntryPtrB1 = regs[3];
	gsJumpValidationPendingB1 = true;
}

// Called from the same 0x3000AD4 watch point as gsJumpValidationCheck (see
// video.c) -- by the time execution reaches there, the real routine has
// already written all 3 fields for THIS call, whether it went through the
// main loop or Block1, so checking here works for either path unmodified.
void gsJumpValidationCheckBlock1(struct GBA* gba) {
	if (!gsJumpValidationPendingB1) {
		return;
	}
	gsJumpValidationPendingB1 = false;
	if (!gba->memory.wram) {
		return;
	}
	const uint8_t* chan = (const uint8_t*) gba->memory.wram + (gsJumpValidationChanB1 - 0x02000000);
	uint32_t realFw, realCount, realPtr;
	memcpy(&realFw, chan + 0x1C, 4);
	memcpy(&realCount, chan + 0x18, 4);
	memcpy(&realPtr, chan + 0x28, 4);
	uint8_t statusAtCheck = chan[0];
	if (realFw == gsJumpValidationPredictedFwB1 && realCount == gsJumpValidationPredictedCountB1 &&
		realPtr == gsJumpValidationPredictedPtrB1) {
		++gsJumpValidationMatchCountB1;
		return;
	}
	bool statusChanged = statusAtCheck != (uint8_t) gsJumpValidationStatusAtPrepareB1;
	if (statusChanged) {
		++gsJumpValidationStatusChangedB1;
	}
	++gsJumpValidationMismatchCountB1;
	static int gsJumpValidationMismatchLogCountB1 = 0;
	if (gsJumpValidationMismatchLogCountB1 < 60) {
		++gsJumpValidationMismatchLogCountB1;
		FILE* bf = fopen("sdmc:/3ds/mgba/block1_writeback_mismatch.log", "a");
		if (bf) {
			fprintf(bf,
				"MISMATCH #%d chan=%X statusChanged=%d statusPrep=%02X statusCheck=%02X entryPtr=%X rawCount=%08X "
				"byteCP3=%02X freq=%X | fw pred=%08X real=%08X | count pred=%08X real=%08X | ptr pred=%08X "
				"real=%08X\n",
				gsJumpValidationMismatchCountB1, gsJumpValidationChanB1, statusChanged,
				gsJumpValidationStatusAtPrepareB1, statusAtCheck, gsJumpValidationEntryPtrB1,
				gsJumpValidationRawCountB1, gsJumpValidationByteCP3B1, gsJumpValidationFreqB1,
				gsJumpValidationPredictedFwB1, realFw, gsJumpValidationPredictedCountB1, realCount,
				gsJumpValidationPredictedPtrB1, realPtr);
			fclose(bf);
		}
	}
}

// Called from GBAStore32 (src/gba/memory.c) on EVERY write to the locked
// channel's count/fw fields (chan+0x18/+0x1C), from ANYWHERE in the whole
// emulated program -- not just the audio mixer ARM routine. Investigating
// why Block1's write-back count/fw don't match gsSynthBlock1Predict's
// formula (see gsJumpValidationPrepareBlock1/CheckBlock1): the real
// mismatches shrink by an amount that scales with the channel's frequency
// divided by ~59.7275 (the GBA's real vblank rate, 2^24/280896 Hz), which
// doesn't appear anywhere in the mixer's own ARM disassembly -- strongly
// suggesting some OTHER routine (likely Thumb, likely a per-vblank
// note-duration/envelope update) also writes these fields. This logs every
// write with the writing PC and mode, so that routine can be identified
// directly instead of guessed at.
void gsChanFieldWrite(struct ARMCore* cpu, uint32_t address, uint32_t value) {
	static int gsChanFieldWriteLogCount = 0;
	if (gsChanFieldWriteLogCount >= 200) {
		return;
	}
	++gsChanFieldWriteLogCount;
	uint32_t pc = (uint32_t) cpu->gprs[ARM_PC];
	bool thumb = cpu->executionMode == MODE_THUMB;
	// ARM_PC reads 2 instructions ahead of the one that just executed (the
	// store) -- 8 bytes ahead in ARM mode, 4 in Thumb -- so subtract that
	// back out to get the actual address of the store instruction itself.
	uint32_t realPc = pc - (thumb ? 4 : 8);
	FILE* f = fopen("sdmc:/3ds/mgba/chanfield_write.log", "a");
	if (f) {
		fprintf(f, "#%d pc=%X (%s) field=%s value=%08X\n", gsChanFieldWriteLogCount, realPc,
			thumb ? "thumb" : "arm", (address & 0xF) == 0x8 ? "count" : "fw", value);
		fclose(f);
	}
}

void gsCountTrace(uint32_t pc, uint32_t r2) {
	static int gsCountTraceLogCount = 0;
	if (gsCountTraceLogCount >= 32) {
		return;
	}
	++gsCountTraceLogCount;
	gsShadowLogf("countTrace #%d: pc=%X r2=%08X", gsCountTraceLogCount, pc, r2);
}

void gsShadowOnExit(struct GBA* gba) {
	if (gsShadowPending < 0 || !gsShadowValid[gsShadowPending]) {
		gsShadowPending = -1;
		return;
	}
	uint32_t base = gsShadowMixBase[gsShadowPending];
	if (!gba->memory.iwram || base < 0x03000000 || base + GS_SHADOW_SAMPLES * 4 > 0x03008000) {
		gsShadowPending = -1;
		return;
	}
	const uint8_t* real = (const uint8_t*) gba->memory.iwram + (base - 0x03000000);
	if (gsShadowPending < 2) {
		int j;
		gsShadowLogf("call %d full dump (before / predicted / real), samples 0-4:", gsShadowPending);
		for (j = 0; j < 5; ++j) {
			int32_t realWord;
			memcpy(&realWord, real + j * 4, 4);
			int32_t beforeWord = j < 4 ? gsShadowBefore[gsShadowPending][j] : 0;
			gsShadowLogf("  s%d: before=%08X predicted=%08X real=%08X pdelta=%d rdelta=%d", j,
				(uint32_t) beforeWord, (uint32_t) gsShadowPredicted[gsShadowPending][j], (uint32_t) realWord,
				(int)(gsShadowPredicted[gsShadowPending][j] - beforeWord), (int)(realWord - beforeWord));
		}
	}
	int i;
	int mismatchesThisCall = 0;
	int firstMismatchSample = -1;
	for (i = 0; i < GS_SHADOW_SAMPLES; ++i) {
		int32_t realWord;
		memcpy(&realWord, real + i * 4, 4);
		if (realWord != gsShadowPredicted[gsShadowPending][i]) {
			if (firstMismatchSample < 0) {
				firstMismatchSample = i;
			}
			++mismatchesThisCall;
		}
	}
	if (mismatchesThisCall == 0) {
		++gsShadowMatchCount;
		gsShadowLogf("call %d: MATCH landmarks=%02X", gsShadowPending, gsShadowLandmarks[gsShadowPending]);
	} else {
		++gsShadowMismatchCount;
		gsShadowLogf("call %d: %d/%d mismatched firstAt=%d landmarks=%02X", gsShadowPending, mismatchesThisCall,
			GS_SHADOW_SAMPLES, firstMismatchSample, gsShadowLandmarks[gsShadowPending]);
	}
	gsShadowPending = -1;
}

void gsShadowPredict(struct GBA* gba, const uint32_t regs[17]) {
	// Check the cheap disqualifiers BEFORE claiming a precious GS_SHADOW_MAX
	// slot -- these used to consume a slot (just like a real attempt) even
	// though they do no diagnostic work at all, and could exhaust the whole
	// budget on an unlucky run (e.g. landmarks=07 investigation: an early
	// stretch of calls with regs[8]!=352 silently used up all 64 slots,
	// leaving zero real FAST PORT data for the entire rest of the session).
	if (regs[2] == 0 || regs[8] != GS_SHADOW_SAMPLES) {
		++gsShadowSkippedCount;
		return;
	}
	if (gsShadowCount >= GS_SHADOW_MAX) {
		return;
	}
	int idx = gsShadowCount++;
	gsShadowValid[idx] = false;

	if (gba->memory.iwram) {
		memcpy(gsShadowBefore[idx], (const uint8_t*) gba->memory.iwram + 0xDF8, sizeof(gsShadowBefore[idx]));
	}
	int r;
	for (r = 0; r < 13; ++r) {
		gsShadowEntryRegs[idx][r] = regs[r];
	}

	int32_t predicted[GS_SHADOW_SAMPLES];
	uint32_t trace[16];
	int traceCount = 0;
	int stepsTaken = 0;
	uint32_t checkpoint[6] = {0, 0, 0, 0, 0, 0};
	bool ok = gsShadowRun(gba, regs, predicted, trace, &traceCount, &stepsTaken, checkpoint, idx);
	gsShadowLandmarks[idx] = checkpoint[0];
	if (idx < 3) {
		gsShadowLogf("call %d run: ok=%d steps=%d landmarks=%02X", idx, ok, stepsTaken, checkpoint[0]);
	}
	if (!ok) {
		++gsShadowSkippedCount;
		return;
	}

	// EARLY-EXIT PATH investigation (2026-10-17, see STATUS.md "the real gap
	// identified"): landmark bit3 (0x08, address 0x0300091C) means this call
	// took the early-exit-from-batch / alternate loop entry -- the branch
	// gsFastPredict has always excluded (reasonOut=5, r2count<=r0v) and
	// `fallthrough.log` shows is now the dominant remaining gap across BOTH
	// bucket 0 and bucket 1. gsShadowRun already successfully re-simulated
	// this call (ok=true), so `predicted` IS correct ground truth for it --
	// dump entry regs + the full accumulator so the real formula can be
	// derived by hand, same discipline as every other path in this file.
	if (checkpoint[0] & 0x08) {
		static int gsEarlyExitCaptureCount = 0;
		if (gsEarlyExitCaptureCount < 6 && gba->memory.wram) {
			++gsEarlyExitCaptureCount;
			char fname[64];
			snprintf(fname, sizeof(fname), "sdmc:/3ds/mgba/earlyexit_%d.log", gsEarlyExitCaptureCount);
			FILE* ef = fopen(fname, "w");
			if (ef) {
				uint32_t r4chan = regs[4];
				uint32_t fwBefore = 0, freqField = 0, typeField = 0;
				if (r4chan >= 0x02000000 && r4chan + 64 <= 0x02040000) {
					const uint8_t* chanE = (const uint8_t*) gba->memory.wram + (r4chan - 0x02000000);
					memcpy(&fwBefore, chanE + 0x1C, 4);
					memcpy(&freqField, chanE + 0x20, 4);
					typeField = chanE[1];
				}
				fprintf(ef,
					"landmarksHit=%02X r2(count)=%X r3(ptr)=%X r4(chan)=%X r5(mix)=%X r8(n)=%X r11(fp_raw)=%X "
					"r12(divfreq)=%X type=%02X frequency=%X fw=%X steps=%d\n",
					checkpoint[0], regs[2], regs[3], r4chan, regs[5], regs[8], regs[11], regs[12], typeField,
					freqField, fwBefore, stepsTaken);
				int k;
				for (k = 0; k < GS_SHADOW_SAMPLES; ++k) {
					fprintf(ef, "%d %d %d\n", k, predicted[k], gsShadowBefore[idx][k]);
				}
				fclose(ef);
			}
		}
	}

	// Shadow-validate the cheap eligibility check against the real
	// landmarks this call actually hit (not wired to anything real --
	// see gsComputeEligibility's comment). "Eligible" should mean exactly
	// landmarks==0x05.
	bool eligiblePredicted = gsComputeEligibility(gba, regs, NULL);
	bool eligibleReal = checkpoint[0] == 0x05;
	if (eligiblePredicted == eligibleReal) {
		++gsEligibilityMatchCount;
	} else {
		++gsEligibilityMismatchCount;
		gsShadowLogf("call %d ELIGIBILITY MISMATCH: predicted=%d real landmarks=%02X (eligibleReal=%d)", idx,
			eligiblePredicted, checkpoint[0], eligibleReal);
	}

	static int gsFastDebugUsed = 0;
	int32_t fastPredicted[GS_SHADOW_SAMPLES];
	gsFastDebugWanted = gsFastDebugUsed < 10;
	if (gsFastPredict(gba, regs, fastPredicted, checkpoint[0], NULL, NULL, NULL, false)) {
		int mismatches = 0;
		int firstBad = -1;
		int s;
		for (s = 0; s < GS_SHADOW_SAMPLES; ++s) {
			if (fastPredicted[s] != predicted[s]) {
				++mismatches;
				if (firstBad < 0) {
					firstBad = s;
				}
			}
		}
		if (mismatches == 0) {
			++gsFastMatchCount;
			if (checkpoint[0] == 0x05) {
				++gsFastMatchCount05;
			} else if (checkpoint[0] == 0x07) {
				++gsFastMatchCount07;
			}
		} else {
			++gsFastMismatchCount;
			if (checkpoint[0] == 0x05) {
				++gsFastMismatchCount05;
			} else if (checkpoint[0] == 0x07) {
				++gsFastMismatchCount07;
			}
			gsShadowLogf("call %d FAST-PORT MISMATCH vs armTable: %d/%d firstAt=%d", idx, mismatches,
				GS_SHADOW_SAMPLES, firstBad);
			if (gsFastDebugWanted && firstBad >= 0) {
				++gsFastDebugUsed;
				gsShadowLogf("call %d is a detailed-debug call, firstBad=%d bucket=%s", idx, firstBad,
					gsFastDebugBucket ? "med/high" : "low");
				gsShadowLogf("  fp=%08X", gsFastDebugFp);
				int k;
				int kStart = firstBad >= 1 ? firstBad - 1 : 0;
				int kEnd = kStart + 8;
				if (kEnd >= GS_SHADOW_SAMPLES) {
					kEnd = GS_SHADOW_SAMPLES - 1;
				}
				for (k = kStart; k <= kEnd; ++k) {
					uint32_t realContribution = (uint32_t) predicted[k] - (uint32_t) gsShadowBefore[idx][k];
					// realR9reg: divide the real per-sample contribution by fp to get
					// real hardware's actual r9reg for this sample directly (not just
					// the raw contribution product) -- much easier to compare against
					// our own fresh/stale candidates at a glance.
					int32_t realR9reg = gsFastDebugFp != 0 ? ((int32_t) realContribution / (int32_t) gsFastDebugFp) : 0;
					gsShadowLogf("  s%d: curByte=%d pl=%d fresh=%08X real_r9mul=%08X realR9=%d", k,
						gsFastDebugCurByte[k], gsFastDebugPl[k], gsFastDebugFreshR9[k], realContribution,
						(int) realR9reg);
				}
			}
			if (idx < 3 && firstBad >= 0) {
				int b0 = firstBad > 0 ? firstBad - 1 : 0;
				gsShadowLogf("  s%d: fast=%08X armTable=%08X", b0, (uint32_t) fastPredicted[b0],
					(uint32_t) predicted[b0]);
				gsShadowLogf("  s%d: fast=%08X armTable=%08X", firstBad, (uint32_t) fastPredicted[firstBad],
					(uint32_t) predicted[firstBad]);
				gsShadowLogf("  regs: r2=%X r3=%X r4=%X r5=%X r8=%X r9=%X r10=%X r11=%X r12=%X", regs[2], regs[3],
					regs[4], regs[5], regs[8], regs[9], regs[10], regs[11], regs[12]);
			}
		}
	} else {
		++gsFastSkippedCount;
	}

	// Independent candidate formula comparison (see gsSynthBucket1PredictV2's
	// own comment) -- same ground truth (`predicted`, from gsShadowRun), same
	// call, run only when this was actually a real landmarks=07 occurrence.
	// Shadow-only, never wired to anything else.
	if (checkpoint[0] == 0x07) {
		static int gsB1V2DebugUsed = 0;
		int32_t v2Predicted[GS_SHADOW_SAMPLES];
		gsB1V2DebugWanted = gsB1V2DebugUsed < 10;
		if (gsSynthBucket1PredictV2(gba, regs, v2Predicted, NULL, NULL, NULL)) {
			int v2Mismatches = 0;
			int v2FirstBad = -1;
			int s2;
			for (s2 = 0; s2 < GS_SHADOW_SAMPLES; ++s2) {
				if (v2Predicted[s2] != predicted[s2]) {
					++v2Mismatches;
					if (v2FirstBad < 0) {
						v2FirstBad = s2;
					}
				}
			}
			if (v2Mismatches == 0) {
				++gsBucket1V2MatchCount;
			} else {
				++gsBucket1V2MismatchCount;
				if (gsBucket1V2MismatchCount <= 10) {
					gsShadowLogf("call %d BUCKET1-V2 MISMATCH vs armTable: %d/%d firstAt=%d", idx, v2Mismatches,
						GS_SHADOW_SAMPLES, v2FirstBad);
				}
				if (gsB1V2DebugWanted && v2FirstBad >= 0) {
					++gsB1V2DebugUsed;
					gsShadowLogf("call %d B1V2 detailed debug, firstBad=%d fp=%08X", idx, v2FirstBad,
						gsB1V2DebugFp);
					int k;
					int kStart = v2FirstBad >= 2 ? v2FirstBad - 2 : 0;
					int kEnd = kStart + 6;
					if (kEnd >= GS_SHADOW_SAMPLES) {
						kEnd = GS_SHADOW_SAMPLES - 1;
					}
					for (k = kStart; k <= kEnd; ++k) {
						uint32_t realContribution = (uint32_t) predicted[k] - (uint32_t) gsShadowBefore[idx][k];
						int32_t realInterpolated =
							gsB1V2DebugFp != 0 ? ((int32_t) realContribution / (int32_t) gsB1V2DebugFp) : 0;
						uint32_t v2Contribution = (uint32_t) v2Predicted[k] - (uint32_t) gsShadowBefore[idx][k];
						int32_t v2Interpolated =
							gsB1V2DebugFp != 0 ? ((int32_t) v2Contribution / (int32_t) gsB1V2DebugFp) : 0;
						gsShadowLogf(
							"  s%d: mine_curByte=%d mine_delta=%d mine_pl=%d mine_fresh=%d "
							"mine_interp=%d(chk=%d) real_interp=%d %s",
							k, gsB1V2DebugCurByte[k], gsB1V2DebugDelta[k], gsB1V2DebugPl[k], gsB1V2DebugFresh[k],
							gsB1V2DebugInterpolated[k], (int) v2Interpolated, (int) realInterpolated,
							k == v2FirstBad ? "<-- FIRST BAD" : "");
					}
				}
			}
		}

		// Bucket 2 candidate, same ground truth, same call. Internally
		// bails (returns false) if this particular call isn't actually
		// bucket 2 -- see gsSynthBucket2PredictV2's own step-range check.
		static int gsB2V2DebugUsed = 0;
		int32_t v2bPredicted[GS_SHADOW_SAMPLES];
		gsB2V2DebugWanted = gsB2V2DebugUsed < 10;
		if (gsSynthBucket2PredictV2(gba, regs, v2bPredicted, NULL, NULL, NULL)) {
			int v2bMismatches = 0;
			int v2bFirstBad = -1;
			int s3;
			for (s3 = 0; s3 < GS_SHADOW_SAMPLES; ++s3) {
				if (v2bPredicted[s3] != predicted[s3]) {
					++v2bMismatches;
					if (v2bFirstBad < 0) {
						v2bFirstBad = s3;
					}
				}
			}
			if (v2bMismatches == 0) {
				++gsBucket2V2MatchCount;
			} else {
				++gsBucket2V2MismatchCount;
				// Dedicated file, NOT gsShadowLogf -- its shared ring buffer
				// (GS_SHADOW_LOG_MAX total messages for the whole session) was
				// confirmed full of other paths' logging by the time real
				// bucket-2 events happen in a normal play session, silently
				// dropping these messages (counter went to 69, zero detail
				// lines ever made it to shadow_validation.log). Same pattern
				// as synth_block1_mismatch.log/synth_block2_mismatch.log.
				if (gsBucket2V2MismatchCount <= 20) {
					FILE* b2f = fopen("sdmc:/3ds/mgba/bucket2_mismatch.log", "a");
					if (b2f) {
						fprintf(b2f, "call %d BUCKET2-V2 MISMATCH vs armTable: %d/%d firstAt=%d fp=%08X\n", idx,
							v2bMismatches, GS_SHADOW_SAMPLES, v2bFirstBad, gsB2V2DebugFp);
						if (v2bFirstBad >= 0) {
							int k;
							int kStart = v2bFirstBad >= 2 ? v2bFirstBad - 2 : 0;
							int kEnd = kStart + 6;
							if (kEnd >= GS_SHADOW_SAMPLES) {
								kEnd = GS_SHADOW_SAMPLES - 1;
							}
							for (k = kStart; k <= kEnd; ++k) {
								uint32_t realContribution2 = (uint32_t) predicted[k] - (uint32_t) gsShadowBefore[idx][k];
								int32_t realInterpolated2 = gsB2V2DebugFp != 0
									? ((int32_t) realContribution2 / (int32_t) gsB2V2DebugFp)
									: 0;
								fprintf(b2f,
									"  s%d: mine_curByte=%d mine_delta=%d mine_byteOff=%u mine_fresh=%d "
									"mine_interp=%d real_interp=%d real_contrib=%d %s\n",
									k, gsB2V2DebugCurByte[k], gsB2V2DebugDelta[k], gsB2V2DebugByteOffset[k],
									gsB2V2DebugFresh[k], gsB2V2DebugInterpolated[k], (int) realInterpolated2,
									(int32_t) realContribution2, k == v2bFirstBad ? "<-- FIRST BAD" : "");
							}
						}
						fclose(b2f);
					}
					// Channel-locked FULL capture: earlier attempts captured
					// "the first 2 mismatches ever", which silently mixed
					// data from different channels across different calls
					// (different steps, different fw continuity), making the
					// hand-verification across captures actively misleading.
					// Lock onto whichever channel produces the FIRST mismatch
					// this session, then keep capturing ONLY that same
					// channel's next several calls -- lets fw/romPos
					// continuity be checked call-to-call for one real note,
					// unambiguously.
					static uint32_t gsB2LockedChan = 0;
					static int gsB2LockedCaptureCount = 0;
					if (gsB2LockedChan == 0) {
						gsB2LockedChan = regs[4];
					}
					if (regs[4] == gsB2LockedChan && gsB2LockedCaptureCount < 6 && gba->memory.rom) {
						++gsB2LockedCaptureCount;
						char fname[64];
						snprintf(fname, sizeof(fname), "sdmc:/3ds/mgba/bucket2_full_%d.log", gsB2LockedCaptureCount);
						FILE* ff = fopen(fname, "w");
						if (ff) {
							uint32_t freqField = 0;
							uint32_t fwField = 0;
							if (gba->memory.wram && regs[4] >= 0x02000000 && regs[4] + 64 <= 0x02040000) {
								memcpy(&freqField,
									(const uint8_t*) gba->memory.wram + (regs[4] - 0x02000000) + 0x20, 4);
								memcpy(&fwField, (const uint8_t*) gba->memory.wram + (regs[4] - 0x02000000) + 0x1C,
									4);
							}
							uint32_t stepField = regs[12] * freqField;
							fprintf(ff,
								"entry r2(count)=%X r3(ptr)=%X r4(chan)=%X r11(fp_raw)=%X r12(divfreq)=%X "
								"frequency=%X fw=%X step=%X loopStepOR=%X\n",
								regs[2], regs[3], regs[4], regs[11], regs[12], freqField, fwField, stepField,
								stepField | 0xFF800000u);
							int k;
							for (k = 0; k < GS_SHADOW_SAMPLES; ++k) {
								uint32_t rc = (uint32_t) predicted[k] - (uint32_t) gsShadowBefore[idx][k];
								int32_t ri = gsB2V2DebugFp != 0 ? ((int32_t) rc / (int32_t) gsB2V2DebugFp) : 0;
								fprintf(ff, "%d %d\n", k, ri);
							}
							fclose(ff);
						}
						uint32_t r3e = regs[3];
						if (r3e >= 0x08000000 && r3e + 4096 <= 0x08000000 + gba->memory.romSize) {
							char rname[64];
							snprintf(rname, sizeof(rname), "sdmc:/3ds/mgba/bucket2_rom_%d.bin",
								gsB2LockedCaptureCount);
							FILE* rf = fopen(rname, "wb");
							if (rf) {
								fwrite((const uint8_t*) gba->memory.rom + (r3e - 0x08000000), 1, 4096, rf);
								fclose(rf);
							}
						}
					}
				}
			}
		}
	}

	memcpy(gsShadowPredicted[idx], predicted, sizeof(predicted));
	gsShadowMixBase[idx] = regs[5];
	gsShadowValid[idx] = true;
	gsShadowPending = idx;
}
#endif // GS_DIAGNOSTICS

void gsShadowDump(void) {
	// CORRECTED (2026-10-17): this whole function used to be gated behind
	// `#ifndef GS_DIAGNOSTICS return;`, which silently made the lightweight
	// HLE jump stats below a no-op in the clean production build too --
	// directly contradicting this comment's own claim that they're "always
	// meaningful... regardless of gsShadowDiagnosticsEnabled". Found by
	// trying to read hle_jump_stats.log mid-session on a clean build and
	// getting nothing no matter how often gsShadowDump() was called. Only
	// the HEAVY diagnostic part below (shadow_validation.log) should be
	// compile-time gated; moved that gate down to where the runtime
	// gsShadowDiagnosticsEnabled check already begins.
	//
	// Lightweight HLE jump stats: gsHleJumpAttemptCount/SuccessCount and the
	// decline-reason counters are incremented unconditionally in gsTryRealJump
	// (no gsShadowDiagnosticsEnabled gate, negligible cost -- just integer
	// increments), so they're always meaningful even in a normal diagnostics
	// build. Dump them to their own file regardless of gsShadowDiagnosticsEnabled,
	// so we can see WHY the real audio jump declined during a specific play
	// session without paying for the heavy per-call shadow_validation.log.
	FILE* fh = fopen("sdmc:/3ds/mgba/hle_jump_stats.log", "w");
	if (fh) {
		fprintf(fh, "FULL JUMP (gsHleJumpEnabled=%d): attempts=%d successes=%d\n",
			gsHleJumpEnabled, gsHleJumpAttemptCount, gsHleJumpSuccessCount);
		fprintf(fh, "BLOCK1 JUMP (gsHleJumpBlock1Enabled=%d): attempts=%d successes=%d\n", gsHleJumpBlock1Enabled,
			gsHleJumpBlock1AttemptCount, gsHleJumpBlock1SuccessCount);
		fprintf(fh, "BUCKET1 JUMP (gsHleJumpBucket1Enabled=%d): attempts=%d successes=%d\n", gsHleJumpBucket1Enabled,
			gsHleJumpBucket1AttemptCount, gsHleJumpBucket1SuccessCount);
		fprintf(fh, "TYPEFIX JUMP (gsHleJumpTypeFixEnabled=%d): attempts=%d successes=%d\n", gsHleJumpTypeFixEnabled,
			gsHleJumpTypeFixAttemptCount, gsHleJumpTypeFixSuccessCount);
		fprintf(fh, "BUCKET2 JUMP (gsHleJumpBucket2Enabled=%d): attempts=%d successes=%d\n", gsHleJumpBucket2Enabled,
			gsHleJumpBucket2AttemptCount, gsHleJumpBucket2SuccessCount);
		fprintf(fh, "BUCKET0 JUMP (gsHleJumpBucket0Enabled=%d): attempts=%d successes=%d\n", gsHleJumpBucket0Enabled,
			gsHleJumpBucket0AttemptCount, gsHleJumpBucket0SuccessCount);
		fprintf(fh, "DECLINE REASONS: eligibility[wram=%d type48=%d bucketMiss=%d] fastPredict[cnt0or352=%d "
			"wram=%d type08=%d romEntry=%d earlyExit=%d iwram=%d romMidLoop=%d landmarksGate=%d]\n",
			gsEligDeclineReason[1], gsEligDeclineReason[2], gsEligDeclineReason[3], gsFPDeclineReason[1],
			gsFPDeclineReason[2], gsFPDeclineReason[3], gsFPDeclineReason[4], gsFPDeclineReason[5],
			gsFPDeclineReason[6], gsFPDeclineReason[7], gsFPDeclineReason[8]);
		fprintf(fh, "BUCKET MISS GROUND TRUTH (shadow-only, never affects real jump): landmarks05=%d "
			"landmarks07=%d other=%d (of %d bucketMiss declines)\n",
			gsBucketMissLandmarks05Count, gsBucketMissLandmarks07Count, gsBucketMissLandmarksOtherCount,
			gsEligDeclineReason[3]);
		extern bool gsHleJumpEarlyExitEnabled;
		extern int gsLCacheLearnCount;
		extern int gsLCacheTrustedCount;
		fprintf(fh, "EARLYEXIT JUMP (gsHleJumpEarlyExitEnabled=%d): stillLearningOrOff=%d jumped=%d\n",
			gsHleJumpEarlyExitEnabled, gsLCacheLearnCount, gsLCacheTrustedCount);
		fprintf(fh, "EARLYEXIT REASON SPLIT: zeroCount=%d partialCount=%d\n", gsEarlyExitZeroLiveCount,
			gsEarlyExitPartialLiveCount);
		extern bool gsHleMemcpyEnabled;
		extern int gsHleMemcpyAttemptCount;
		extern int gsHleMemcpySuccessCount;
		fprintf(fh, "MEMCPY LOOP JUMP (gsHleMemcpyEnabled=%d): attempts=%d successes=%d\n", gsHleMemcpyEnabled,
			gsHleMemcpyAttemptCount, gsHleMemcpySuccessCount);
#ifdef GS_DIAGNOSTICS
		extern int gsMemcpyValidateMatchCount;
		extern int gsMemcpyValidateMismatchCount;
		extern int gsMemcpyValidateTimeoutCount;
		extern int gsMemcpyValidateAbandonedCount;
		extern int gsMemcpySeenKnownReturnPcCount;
		fprintf(fh, "MEMCPY LOOP VALIDATE: match=%d mismatch=%d timedOut=%d abandoned=%d seenReturnPc=%d\n",
			gsMemcpyValidateMatchCount, gsMemcpyValidateMismatchCount, gsMemcpyValidateTimeoutCount,
			gsMemcpyValidateAbandonedCount, gsMemcpySeenKnownReturnPcCount);
#endif
		fclose(fh);
	}

#ifdef GS_DIAGNOSTICS
	if (!gsShadowDiagnosticsEnabled) {
		return;
	}
	FILE* f = fopen("sdmc:/3ds/mgba/shadow_validation.log", "w");
	if (!f) {
		return;
	}
	fprintf(f, "matched=%d mismatched=%d skipped=%d (of %d total calls seen)\n",
		gsShadowMatchCount, gsShadowMismatchCount, gsShadowSkippedCount, gsShadowCount);
	fprintf(f, "FAST PORT vs armTable: matched=%d mismatched=%d skipped=%d\n",
		gsFastMatchCount, gsFastMismatchCount, gsFastSkippedCount);
	fprintf(f, "  by landmarks: 05[matched=%d mismatched=%d] 07[matched=%d mismatched=%d]\n", gsFastMatchCount05,
		gsFastMismatchCount05, gsFastMatchCount07, gsFastMismatchCount07);
	fprintf(f, "BUCKET1-V2 CANDIDATE (shadow-only, independent formula from the prologue capture): matched=%d "
		"mismatched=%d\n",
		gsBucket1V2MatchCount, gsBucket1V2MismatchCount);
	fprintf(f, "BUCKET2-V2 CANDIDATE (shadow-only, high-pitch variable-advance formula): matched=%d mismatched=%d\n",
		gsBucket2V2MatchCount, gsBucket2V2MismatchCount);
	fprintf(f, "ELIGIBILITY CHECK (shadow-only, not wired to anything real): matched=%d mismatched=%d\n",
		gsEligibilityMatchCount, gsEligibilityMismatchCount);
	fprintf(f, "FULL JUMP VALIDATION (shadow-only, gsHleJumpEnabled=%d): matched=%d mismatched=%d | real jump "
		"attempts=%d successes=%d\n",
		gsHleJumpEnabled, gsJumpValidationMatchCount, gsJumpValidationMismatchCount, gsHleJumpAttemptCount,
		gsHleJumpSuccessCount);
	fprintf(f, "BLOCK1 REAL JUMP (gsHleJumpBlock1Enabled=%d): attempts=%d successes=%d\n", gsHleJumpBlock1Enabled,
		gsHleJumpBlock1AttemptCount, gsHleJumpBlock1SuccessCount);
	fprintf(f, "REAL JUMP DECLINE REASONS: eligibility[wram=%d type48=%d bucketMiss=%d] fastPredict[cnt0or352=%d "
		"wram=%d type08=%d romEntry=%d earlyExit=%d iwram=%d romMidLoop=%d landmarksGate=%d]\n",
		gsEligDeclineReason[1], gsEligDeclineReason[2], gsEligDeclineReason[3], gsFPDeclineReason[1],
		gsFPDeclineReason[2], gsFPDeclineReason[3], gsFPDeclineReason[4], gsFPDeclineReason[5],
		gsFPDeclineReason[6], gsFPDeclineReason[7], gsFPDeclineReason[8]);
	fprintf(f, "SYNTH BLOCK1 MODEL (shadow-only, never affects the real jump): attempts=%d match=%d mismatch=%d "
		"declined[wram=%d rom=%d notBlock1=%d iwram=%d]\n",
		gsSynthBlock1Attempts, gsSynthBlock1Match, gsSynthBlock1Mismatch, gsSynthBlock1Declined[1],
		gsSynthBlock1Declined[2], gsSynthBlock1Declined[3], gsSynthBlock1Declined[4]);
	fprintf(f, "BLOCK1 WRITE-BACK VALIDATION (shadow-only, never affects the real jump): matched=%d mismatched=%d "
		"(of which statusChanged=%d, likely a mid-frame retrigger rather than a formula bug)\n",
		gsJumpValidationMatchCountB1, gsJumpValidationMismatchCountB1, gsJumpValidationStatusChangedB1);
	fprintf(f, "BUCKET1 WRITE-BACK VALIDATION (shadow-only, never affects the real jump): matched=%d mismatched=%d\n",
		gsJumpValidationMatchCountBucket1, gsJumpValidationMismatchCountBucket1);
	fprintf(f, "BUCKET2 WRITE-BACK VALIDATION (shadow-only, never affects the real jump): matched=%d mismatched=%d\n",
		gsJumpValidationMatchCountBucket2, gsJumpValidationMismatchCountBucket2);
	fprintf(f, "BUCKET0 WRITE-BACK VALIDATION (shadow-only, never affects the real jump): matched=%d mismatched=%d\n",
		gsJumpValidationMatchCountBucket0, gsJumpValidationMismatchCountBucket0);
	fprintf(f, "BUCKET0 PREPARE DECLINE: wram=%d type=%d notB0=%d fastPredict=%d\n", gsB0PrepDecline[1],
		gsB0PrepDecline[2], gsB0PrepDecline[3], gsB0PrepDecline[4]);
	fprintf(f, "TYPEFIX WRITE-BACK VALIDATION (shadow-only): matched=%d mismatched=%d | ACC matched=%d mismatched=%d\n",
		gsJumpValidationMatchCountTypeFix, gsJumpValidationMismatchCountTypeFix,
		gsJumpValidationAccMatchCountTypeFix, gsJumpValidationAccMismatchCountTypeFix);
	fprintf(f, "SYNTH BLOCK2 MODEL (shadow-only, never affects the real jump): attempts=%d match=%d mismatch=%d "
		"declined[wram=%d rom=%d notBlock2=%d iwram=%d]\n",
		gsSynthBlock2Attempts, gsSynthBlock2Match, gsSynthBlock2Mismatch, gsSynthBlock2Declined[1],
		gsSynthBlock2Declined[2], gsSynthBlock2Declined[3], gsSynthBlock2Declined[4]);
	int i;
	for (i = 0; i < gsShadowLogCount; ++i) {
		fprintf(f, "%s\n", gsShadowLog[i]);
	}
	fclose(f);
#endif // GS_DIAGNOSTICS
}
#endif // __3DS__
