/* Copyright (c) 2013-2015 Jeffrey Pfau
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#include "gba/renderers/software-private.h"

#include <mgba/core/cache-set.h>
#include <mgba/internal/arm/macros.h>
#include <mgba/internal/gba/io.h>
#include <mgba/internal/gba/memory.h>
#include <mgba/internal/gba/renderers/cache-set.h>

#include <mgba-util/memory.h>

#ifdef __3DS__
#include <3ds.h>
// Stereo sprite layer, written by the renderer straight in the sprite
// texture's upload format (RGBA5551, 256-pixel rows, alpha 0 = no sprite):
// the 3DS frontend points this at its linear-memory upload buffer, so the
// frame can be transferred as is with no conversion pass.
uint16_t* gsSpriteTexRows = NULL;
// Whether each line's sprite row holds any sprite pixel.
bool gsSpriteRowUsed[160];

// Golden Sun UI on the bottom screen: with gsUiSplit, BG0 and priority-0
// sprites (windows, their text, portraits) are left out of the frame and
// composed on their own into gsUiTexRows (same format as the sprite rows),
// which the frontend (gs-minimap.c) owns, uploads when gsUiDirty and draws
// on the bottom screen.
bool gsUiSplit = false;
// Lines the split applies to (battle: only the HUD and the bottom panel,
// the target cursor and names in between stay in the frame), and a value
// that changes whenever that set does, so lines get re-rendered.
bool gsUiRowSplit[160];
uint8_t gsUiLayout = 0;
// BG1 at priority 0 is UI too (battle: the command icons); elsewhere it's
// part of the map.
bool gsUiWithBg1 = false;
// Outside battle: split only frames with one of the game's windows up (BG0
// tiles in palette 15), and send down only the priority-0 sprites over one
// (text, portrait, prompt), not a Psynergy cast's hand next to a dialog.
// Decided at each frame's line 0, with that frame's VRAM: gsUiSplitFrame.
bool gsUiNeedWindow = false;
// Only the priority-0 sprites touching a window are UI (dialogs: a Psynergy
// cast may be on screen); otherwise all of them (battle, the field menu,
// whose icons sit beside its windows).
bool gsUiObjsByWindow = false;
bool gsUiSplitFrame = false;
// Battle effects in 3D (frontend option gsFx3d): 0 off; 2 the alpha-blended
// effect layers float whole with the sprites (the mix path below).
int gsFx3dMode = 0;
// Battle letterbox off (frontend option gsBattleFill): Golden Sun's battle
// animations letterbox the screen with window 0 over lines 16-135 (full
// width) and WINOUT showing only BG0 (the text) and sprites; with this, the
// lines outside it in a battle take window 0's layers too, so the battle
// background shows there.
bool gsBattleFullBg = false;
static bool gsUiComposeFrame = false;
static bool gsBg0MapDirty = true;
// Bumped on every write to BG0's map, to cache counts over it.
static uint32_t gsBg0MapWrites = 0;
// Outside battle the split is decided here at each frame's line 0, from
// the game's own menu flag (EWRAM 0x02030172 in Golden Sun) read then: read before the
// frame it lagged one frame and the menu's icons showed on top as it
// opened. Set by the frontend: the game's EWRAM, the field style (0 off, 1
// dialogs, 2 dialogs and menus, 3 menus) and whether the map screen is up.
const uint8_t* gsUiGameRam = NULL;
int gsUiFieldMode = 0;
bool gsUiMapScreen = false;

#ifdef GS_PERF_LOG
// Trace of the frames around a menu opening (sdmc:/3ds/mgba/ui_trace.log):
// per frame, the menu flag at line 0, the split, and the priority-0
// sprites on screen, how many counted as UI, OAM / BG0 writes mid-frame.
struct GsUiTrace {
	uint32_t frame;
	uint8_t menu, split, byWindow, compose;
	uint8_t prio0, ui, oamMid, bg0Mid;
};
static struct GsUiTrace gsUiTraceRing[64];
static uint32_t gsUiTraceFrame = 0;
static bool gsUiTraceOn = false; // uitrace.on is there
static int gsUiTraceLeft = 0;
static uint8_t gsUiTraceMenu = 0;
static uint8_t gsUiTraceOamMid = 0, gsUiTraceBg0Mid = 0;

static void _gsUiTraceDump(void) {
	// Only with sdmc:/3ds/mgba/uitrace.on (SD writes stall frames).
	static int enabled = -1;
	if (enabled < 0) {
		FILE* on = fopen("sdmc:/3ds/mgba/uitrace.on", "r");
		enabled = on != NULL;
		if (on) {
			fclose(on);
		}
	}
	if (!enabled) {
		return;
	}
	FILE* f = fopen("sdmc:/3ds/mgba/ui_trace.log", "a");
	if (!f) {
		return;
	}
	int i;
	for (i = 0; i < 64; ++i) {
		const struct GsUiTrace* t = &gsUiTraceRing[(gsUiTraceFrame + 1 + i) & 63];
		fprintf(f, "f%u menu=%u split=%u byWin=%u compose=%u prio0=%u ui=%u oamMid=%u bg0Mid=%u\n", t->frame, t->menu,
		        t->split, t->byWindow, t->compose, t->prio0, t->ui, t->oamMid, t->bg0Mid);
	}
	fprintf(f, "--\n");
	fclose(f);
}
#endif
// Battle: messages go down too (style 2), not only in the command phase.
bool gsUiBattleAll = false;

extern uint16_t* gsUiTexRows;
extern bool gsUiRowUsed[160];
extern volatile bool gsUiDirty;
struct GsFrameReq gsFrameReq;
struct GsDisplaySlot gsDisplay[2];
volatile uint32_t gsFramesRendered = 0;
volatile uint32_t gsUiChangedFrame = 0;
// The current frame's latched settings (render thread): stereo sprites
// split out, and the game RAM values read at its line 0.
static bool gsStripNow = false;
static bool gsLatchHasRam = false;
static bool gsLatchMenu = false;
static bool gsLatchInGame = false;
static bool gsLatchCommands = false;
static uint8_t gsLatchMenuRaw = 0;
static uint16_t gsLatchRegs[4];
// The latch for the coming line 0 arrived (threaded video); otherwise the
// renderer takes it itself there.
static bool gsLatched = false;

// Main thread, at the frame's line 0.
void gsFrameLatchEncode(uint16_t regs[4]) {
	const struct GsFrameReq* q = &gsFrameReq;
	uint8_t menuRaw = 0;
	bool commands = false;
	bool inGame = false;
	if (q->gameRam) {
		menuRaw = q->gameRam[q->menuOff];
		// Battle: the command phase (Golden Sun's 0x02030003 == 2), when BG1
		// is the icon row.
		commands = q->phaseOff && q->gameRam[q->phaseOff] == 2;
		// Map ID 2 up: the intro, title and start menu have priority-0
		// sprites and stale RAM.
		inGame = (q->gameRam[q->mapIdOff] | (q->gameRam[q->mapIdOff + 1] << 8)) >= 2;
	}
	regs[0] = q->split | (q->withBg1 << 1) | (q->needWindow << 2) | (q->objsByWindow << 3) | (q->mapScreen << 4) |
	          (q->battleAll << 5) | (q->strip << 6) | ((q->gameRam != NULL) << 7) | ((q->layout & 3) << 8) |
	          ((q->fieldMode & 3) << 10) | (inGame << 12) | ((menuRaw != 0) << 13) | (commands << 14);
	regs[1] = q->dialogHide;
	regs[2] = q->dialogBlend;
	regs[3] = menuRaw;
}

static void _gsLatchApply(const uint16_t* regs) {
	uint16_t f = regs[0];
	gsUiSplit = f & 1;
	gsUiWithBg1 = (f >> 1) & 1;
	gsUiNeedWindow = (f >> 2) & 1;
	gsUiObjsByWindow = (f >> 3) & 1;
	gsUiMapScreen = (f >> 4) & 1;
	gsUiBattleAll = (f >> 5) & 1;
	gsStripNow = (f >> 6) & 1;
	gsLatchHasRam = (f >> 7) & 1;
	uint8_t layout = (f >> 8) & 3;
	// The rows for layout 0 (all of them) too, the first time: the frontend
	// used to set them at game load, and the field never changes layout.
	static bool rowsSet = false;
	if (layout != gsUiLayout || !rowsSet) {
		rowsSet = true;
		int y;
		for (y = 0; y < 160; ++y) {
			gsUiRowSplit[y] = !layout || layout == 3 || y < 32 || (layout == 2 && y >= 119);
		}
		gsUiLayout = layout;
	}
	gsUiFieldMode = (f >> 10) & 3;
	gsLatchInGame = (f >> 12) & 1;
	gsLatchMenu = (f >> 13) & 1;
	gsLatchCommands = (f >> 14) & 1;
	extern uint16_t gsDialogHideMask;
	extern uint16_t gsDialogBlendMask;
	gsDialogHideMask = regs[1];
	gsDialogBlendMask = regs[2];
	gsLatchMenuRaw = regs[3];
}

#ifdef GS_PERF_LOG
// Render thread time per part of the frame's lines (perf builds), into the
// display slot: sprites (preprocess, both passes), backgrounds composed
// (first pass), the second pass of stereo mix lines, postprocess (+ dialog
// blend), the UI rows composed, the stereo layer's own loops, the UI's
// checks (line 0 analysis, each line's battle panel tests) and its sprite
// pass; and lines drawn / mix lines.
enum { GS_RP_SPR, GS_RP_COMP, GS_RP_MIX, GS_RP_POST, GS_RP_UI, GS_RP_ST, GS_RP_UICHK, GS_RP_UISPR, GS_RP_PRE, GS_RP_OUT, GS_RP_N };
static u64 gsRenderPart[GS_RP_N];
static uint32_t gsRenderLines, gsRenderMixLines;
// Some 30 reads a line cost over a millisecond a frame: one frame in 8 is
// measured, the others repeat its figures.
static bool gsRpOn = true;
static float gsRpLastMs[GS_RP_N];
#define GS_RP_T(VAR) VAR = gsRpOn ? svcGetSystemTick() : 0
#define GS_RP_ADD(PART, VAR) \
	do { \
		if (gsRpOn) { \
			gsRenderPart[PART] += svcGetSystemTick() - (VAR); \
		} \
	} while (0)
#else
#define GS_RP_T(VAR)
#define GS_RP_ADD(PART, VAR)
#endif

// The frame (gsFramesRendered + 1) each line was last drawn in (lines left
// as they were are skipped by the renderer), and whether the next two
// publishes copy everything (start, reset, state load).
static uint32_t gsRowFrame[GBA_VIDEO_VERTICAL_PIXELS];
static int gsPublishFull = 2;

// The frame's last pixel is out: copy what the frontend shows into the
// next display slot, then count the frame. The slot holds the frame before
// last, so only lines drawn in this frame or the previous one change.
static void _gsPublishFrame(struct GBAVideoSoftwareRenderer* softwareRenderer) {
	if (!gsDisplay[0].frame || !softwareRenderer->outputBuffer) {
		return;
	}
	static bool uiChangedLast = false;
#ifdef GS_PERF_LOG
	extern u64 gsFrameStartTicks, gsFrameBusyTicks;
	u64 copyT0 = svcGetSystemTick();
#endif
	uint32_t frameNo = gsFramesRendered + 1;
	struct GsDisplaySlot* slot = &gsDisplay[frameNo & 1];
	bool full = gsPublishFull > 0;
	if (full) {
		--gsPublishFull;
	}
	size_t stride = softwareRenderer->outputBufferStride;
	bool sprites = gsSpriteTexRows && slot->spriteRows;
	bool uiChanged = gsUiDirty;
	gsUiDirty = false;
	bool ui = gsUiTexRows && slot->uiRows && (uiChanged || uiChangedLast || full);
	int y;
	for (y = 0; y < GBA_VIDEO_VERTICAL_PIXELS; ++y) {
		if (!full && frameNo - gsRowFrame[y] > 1) {
			continue;
		}
		memcpy(&slot->frame[stride * y], &softwareRenderer->outputBuffer[stride * y],
		       GBA_VIDEO_HORIZONTAL_PIXELS * sizeof(mColor));
		// A row not marked used is all zero, here and in the slot (its flags
		// are still the frame before last's): nothing to copy then.
		if (sprites && (full || gsSpriteRowUsed[y] || slot->spriteRowUsed[y])) {
			memcpy(&slot->spriteRows[256 * y], &gsSpriteTexRows[256 * y], GBA_VIDEO_HORIZONTAL_PIXELS * sizeof(uint16_t));
		}
		if (ui) {
			memcpy(&slot->uiRows[256 * y], &gsUiTexRows[256 * y], GBA_VIDEO_HORIZONTAL_PIXELS * sizeof(uint16_t));
		}
	}
	if (sprites) {
		memcpy(slot->spriteRowUsed, gsSpriteRowUsed, sizeof(slot->spriteRowUsed));
	}
	memcpy(slot->uiRowUsed, gsUiRowUsed, sizeof(slot->uiRowUsed));
	uiChangedLast = uiChanged;
	slot->strip = gsStripNow;
	slot->uiSplitFrame = gsUiSplitFrame;
#ifdef GS_PERF_LOG
	u64 copyT1 = svcGetSystemTick();
	slot->copyMs = (float) ((copyT1 - copyT0) / CPU_TICKS_PER_MSEC);
	slot->busyMs = (float) ((gsFrameBusyTicks + copyT1 - copyT0) / CPU_TICKS_PER_MSEC);
	slot->wallMs = gsFrameStartTicks ? (float) ((copyT1 - gsFrameStartTicks) / CPU_TICKS_PER_MSEC) : 0;
	gsFrameBusyTicks = 0;
	int p;
	for (p = 0; p < GS_RP_N; ++p) {
		if (gsRpOn) {
			gsRpLastMs[p] = (float) (gsRenderPart[p] / CPU_TICKS_PER_MSEC);
			gsRenderPart[p] = 0;
		}
		slot->partMs[p] = gsRpLastMs[p];
	}
	gsRpOn = !(frameNo & 7);
	slot->lines = gsRenderLines;
	slot->mixLines = gsRenderMixLines;
	gsRenderLines = gsRenderMixLines = 0;
#endif
	if (uiChanged) {
		gsUiChangedFrame = frameNo;
	}
	__sync_synchronize();
	++gsFramesRendered;
	extern void gsVideoFrameDone(void);
	gsVideoFrameDone();
}
// software-mode0.c: which BG0 tiles a draw takes (0 all, 1 windows, 2 rest),
// and what counts as a window's.
extern int gsBg0PalSel;
extern uint8_t gsBg0UiMask[32 * 32];
extern bool gsBg0AllUi;
// Which OAM entries are UI this frame (priority 0, and over or touching a
// window when gsUiNeedWindow), decided at line 0.
static bool gsUiObjIsUi[128];
uint16_t* gsUiTexRows = NULL;
bool gsUiRowUsed[160];
volatile bool gsUiDirty = false;
static uint32_t gsUiSpriteLayer[GBA_VIDEO_HORIZONTAL_PIXELS];
// Words in each UI row's key (_gsUiComposeRow); 0: none (row changed some
// other way).
static uint16_t gsUiKeyLen[GBA_VIDEO_VERTICAL_PIXELS];
// Which sprites GBAVideoSoftwareRendererPreprocessSpriteLayer draws: -1
// all, 0 priority 0 only, 1 the others.
static int gsSpritePrio = -1;
// Stereo frames. The floating sprite layer is drawn opaque over everything,
// but sprites can be mixed with what's behind them (semi-transparent ones,
// or all of them with OBJ as alpha target 1: the intro's sun is a dark box
// added onto the sky). Lines like that ("mix" lines: a semi-transparent
// sprite on it, noted while preprocessing with gsSemiDetect, or OBJ alpha)
// are composed twice, with their sprites (as with 3D off) and without;
// where a sprite changes the picture and either shows as it is or is mixed
// in from a colour that isn't near black, that pixel floats with the
// composed colour and the frame gets the one without; elsewhere (the dark
// box an additive glow sits on) the frame keeps the composed pixel, flat.
static bool gsSemiDetect;
static bool gsSemiSeen;
// Plain stereo lines: the sprite pixels that went up (FLAG_UNWRITTEN: none),
// with their flags, for the check against backgrounds in front. Mix lines:
// the line's sprite layer.
static uint32_t gsStereoPx[GBA_VIDEO_HORIZONTAL_PIXELS];
// Columns the postprocess covers: all, but only the sprites' span in the
// second pass of a mix line (the merge takes the first pass elsewhere;
// every pixel is done on its own).
static int gsPostX0 = 0, gsPostX1 = GBA_VIDEO_HORIZONTAL_PIXELS;
// Mix lines: the row as preprocessing left it (backdrop, OBJ window marks)
// and the line composed with its sprites.
static uint32_t gsMixRow0[GBA_VIDEO_HORIZONTAL_PIXELS];
static uint32_t gsMixA[GBA_VIDEO_HORIZONTAL_PIXELS];

// GBA LCD color correction, applied where palette entries are converted (so
// it costs nothing per pixel and the stereo sprite layer matches). Two LUTs:
// gsSetColorCorrection fills the one not in use, then publishes it, because
// the video thread may be converting a palette entry at the same time.
#include <math.h>
static mColor gsColorLutBuf[2][0x8000];
static const mColor* volatile gsColorLut = NULL;

// level: 0 off, 1 soft, 2 medium, 3 full. Full is the classic GBA LCD
// model (higan/byuu: LCD gamma 4.0, channel cross-talk matrix, sRGB-ish
// gamma 2.2 out), which darkens midtones and tames whites the way the
// unlit GBA screen did; the lower levels mix it with the raw colors.
void gsSetColorCorrection(int level) {
	static const float mixes[4] = { 0.0f, 0.35f, 0.65f, 1.0f };
	if (level <= 0 || level > 3) {
		gsColorLut = NULL;
		return;
	}
	mColor* lut = gsColorLutBuf[gsColorLut == gsColorLutBuf[0] ? 1 : 0];
	float lin[32];
	float outGamma[1025];
	int i;
	for (i = 0; i < 32; ++i) {
		lin[i] = powf(i / 31.0f, 4.0f);
	}
	// Channel sums reach 305/255, so the gamma table spans 0-1.2.
	for (i = 0; i <= 1024; ++i) {
		outGamma[i] = powf(i * 1.2f / 1024.0f, 1.0f / 2.2f) * (255.0f / 280.0f);
	}
	float mix = mixes[level];
	unsigned c;
	for (c = 0; c < 0x8000; ++c) {
		int r = c & 0x1F;
		int g = (c >> 5) & 0x1F;
		int b = (c >> 10) & 0x1F;
		float cr = (50.0f * lin[g] + 255.0f * lin[r]) / 255.0f;
		float cg = (30.0f * lin[b] + 230.0f * lin[g] + 10.0f * lin[r]) / 255.0f;
		float cb = (220.0f * lin[b] + 10.0f * lin[g] + 50.0f * lin[r]) / 255.0f;
		cr = outGamma[(int) (cr * (1024.0f / 1.2f) + 0.5f)];
		cg = outGamma[(int) (cg * (1024.0f / 1.2f) + 0.5f)];
		cb = outGamma[(int) (cb * (1024.0f / 1.2f) + 0.5f)];
		cr = r / 31.0f + (cr - r / 31.0f) * mix;
		cg = g / 31.0f + (cg - g / 31.0f) * mix;
		cb = b / 31.0f + (cb - b / 31.0f) * mix;
		// mColor here is RGB565: R:11-15 G:5-10 B:0-4.
		lut[c] = (mColor) (((int) (cr * 31.0f + 0.5f) << 11) | ((int) (cg * 63.0f + 0.5f) << 5) | (int) (cb * 31.0f + 0.5f));
	}
	gsColorLut = lut;
}
#ifdef GS_DIAGNOSTICS
float gsRenderAccumMs = 0;
#endif
#endif

#define DIRTY_SCANLINE(R, Y) R->scanlineDirty[Y >> 5] |= (1U << (Y & 0x1F))
#define CLEAN_SCANLINE(R, Y) R->scanlineDirty[Y >> 5] &= ~(1U << (Y & 0x1F))
#define SOFTWARE_MAGIC 0x6E727773

static void GBAVideoSoftwareRendererInit(struct GBAVideoRenderer* renderer);
static void GBAVideoSoftwareRendererDeinit(struct GBAVideoRenderer* renderer);
static void GBAVideoSoftwareRendererReset(struct GBAVideoRenderer* renderer);
static uint32_t GBAVideoSoftwareRendererId(const struct GBAVideoRenderer* renderer);
static bool GBAVideoSoftwareRendererLoadState(struct GBAVideoRenderer* renderer, const void* state, size_t size);
static void GBAVideoSoftwareRendererSaveState(struct GBAVideoRenderer* renderer, void** state, size_t* size);
static void GBAVideoSoftwareRendererWriteVRAM(struct GBAVideoRenderer* renderer, uint32_t address);
static void GBAVideoSoftwareRendererWriteOAM(struct GBAVideoRenderer* renderer, uint32_t oam);
static void GBAVideoSoftwareRendererWritePalette(struct GBAVideoRenderer* renderer, uint32_t address, uint16_t value);
static uint16_t GBAVideoSoftwareRendererWriteVideoRegister(struct GBAVideoRenderer* renderer, uint32_t address, uint16_t value);
static void GBAVideoSoftwareRendererDrawScanline(struct GBAVideoRenderer* renderer, int y);
static void GBAVideoSoftwareRendererFinishFrame(struct GBAVideoRenderer* renderer);
#ifdef GS_PERF_LOG
uint32_t gsFbHash = 2166136261u;
unsigned gsFbFrames = 0;
#endif
static void GBAVideoSoftwareRendererGetPixels(struct GBAVideoRenderer* renderer, size_t* stride, const void** pixels);
static void GBAVideoSoftwareRendererPutPixels(struct GBAVideoRenderer* renderer, size_t stride, const void* pixels);

static void GBAVideoSoftwareRendererUpdateDISPCNT(struct GBAVideoSoftwareRenderer* renderer);
static void GBAVideoSoftwareRendererWriteBGCNT(struct GBAVideoSoftwareRenderer* renderer, struct GBAVideoSoftwareBackground* bg, uint16_t value);
static void GBAVideoSoftwareRendererWriteBGX_LO(struct GBAVideoSoftwareBackground* bg, uint16_t value);
static void GBAVideoSoftwareRendererWriteBGX_HI(struct GBAVideoSoftwareBackground* bg, uint16_t value);
static void GBAVideoSoftwareRendererWriteBGY_LO(struct GBAVideoSoftwareBackground* bg, uint16_t value);
static void GBAVideoSoftwareRendererWriteBGY_HI(struct GBAVideoSoftwareBackground* bg, uint16_t value);
static void GBAVideoSoftwareRendererWriteBLDCNT(struct GBAVideoSoftwareRenderer* renderer, uint16_t value);

static void GBAVideoSoftwareRendererStepWindow(struct GBAVideoSoftwareRenderer* renderer, int y);
static void GBAVideoSoftwareRendererPreprocessBuffer(struct GBAVideoSoftwareRenderer* renderer);
static void GBAVideoSoftwareRendererPostprocessBuffer(struct GBAVideoSoftwareRenderer* renderer);
static int GBAVideoSoftwareRendererPreprocessSpriteLayer(struct GBAVideoSoftwareRenderer* renderer, int y);

static void _updatePalettes(struct GBAVideoSoftwareRenderer* renderer);
static void _updateFlags(struct GBAVideoSoftwareRenderer* renderer, struct GBAVideoSoftwareBackground* bg);

static void _breakWindow(struct GBAVideoSoftwareRenderer* softwareRenderer, struct WindowN* win);
static void _breakWindowInner(struct GBAVideoSoftwareRenderer* softwareRenderer, struct WindowN* win);

void GBAVideoSoftwareRendererCreate(struct GBAVideoSoftwareRenderer* renderer) {
	memset(renderer, 0, sizeof(*renderer));
	renderer->d.init = GBAVideoSoftwareRendererInit;
	renderer->d.reset = GBAVideoSoftwareRendererReset;
	renderer->d.deinit = GBAVideoSoftwareRendererDeinit;
	renderer->d.rendererId = GBAVideoSoftwareRendererId;
	renderer->d.loadState = GBAVideoSoftwareRendererLoadState;
	renderer->d.saveState = GBAVideoSoftwareRendererSaveState;
	renderer->d.writeVideoRegister = GBAVideoSoftwareRendererWriteVideoRegister;
	renderer->d.writeVRAM = GBAVideoSoftwareRendererWriteVRAM;
	renderer->d.writeOAM = GBAVideoSoftwareRendererWriteOAM;
	renderer->d.writePalette = GBAVideoSoftwareRendererWritePalette;
	renderer->d.drawScanline = GBAVideoSoftwareRendererDrawScanline;
	renderer->d.finishFrame = GBAVideoSoftwareRendererFinishFrame;
	renderer->d.getPixels = GBAVideoSoftwareRendererGetPixels;
	renderer->d.putPixels = GBAVideoSoftwareRendererPutPixels;

	renderer->d.disableBG[0] = false;
	renderer->d.disableBG[1] = false;
	renderer->d.disableBG[2] = false;
	renderer->d.disableBG[3] = false;
	renderer->d.disableOBJ = false;
	renderer->d.disableWIN[0] = false;
	renderer->d.disableWIN[1] = false;
	renderer->d.disableOBJWIN = false;

	renderer->d.highlightBG[0] = false;
	renderer->d.highlightBG[1] = false;
	renderer->d.highlightBG[2] = false;
	renderer->d.highlightBG[3] = false;
	int i;
	for (i = 0; i < 128; ++i) {
		renderer->d.highlightOBJ[i] = false;
	}
	renderer->d.highlightColor = M_COLOR_WHITE;
	renderer->d.highlightAmount = 0;

	renderer->temporaryBuffer = NULL;
}

static void GBAVideoSoftwareRendererInit(struct GBAVideoRenderer* renderer) {
	GBAVideoSoftwareRendererReset(renderer);

	struct GBAVideoSoftwareRenderer* softwareRenderer = (struct GBAVideoSoftwareRenderer*) renderer;

	int y;
	for (y = 0; y < GBA_VIDEO_VERTICAL_PIXELS; ++y) {
		mColor* row = &softwareRenderer->outputBuffer[softwareRenderer->outputBufferStride * y];
		int x;
		for (x = 0; x < GBA_VIDEO_HORIZONTAL_PIXELS; ++x) {
			row[x] = M_COLOR_WHITE;
		}
	}
}

static void GBAVideoSoftwareRendererReset(struct GBAVideoRenderer* renderer) {
	struct GBAVideoSoftwareRenderer* softwareRenderer = (struct GBAVideoSoftwareRenderer*) renderer;
	int i;
#ifdef __3DS__
	gsPublishFull = 2;
	memset(gsUiKeyLen, 0, sizeof(gsUiKeyLen));
	// A state load replaces VRAM without writeVRAM: BG0's map caches (the
	// battle's name strip / message tests, the windows) start over.
	gsBg0MapDirty = true;
	++gsBg0MapWrites;
#endif

	softwareRenderer->dispcnt = 0x0080;

	softwareRenderer->target1Obj = 0;
	softwareRenderer->target1Bd = 0;
	softwareRenderer->target2Obj = 0;
	softwareRenderer->target2Bd = 0;
	softwareRenderer->blendEffect = BLEND_NONE;
	for (i = 0; i < 1024; i += 2) {
		uint16_t entry;
		LOAD_16(entry, i, softwareRenderer->d.palette);
		GBAVideoSoftwareRendererWritePalette(renderer, i, entry);
	}
	softwareRenderer->blendDirty = false;
	_updatePalettes(softwareRenderer);

	softwareRenderer->blda = 0;
	softwareRenderer->bldb = 0;
	softwareRenderer->bldy = 0;

	softwareRenderer->winN[0] = (struct WindowN) { .control = { .priority = 0 } };
	softwareRenderer->winN[1] = (struct WindowN) { .control = { .priority = 1 } };
	softwareRenderer->objwin = (struct WindowControl) { .priority = 2 };
	softwareRenderer->winout = (struct WindowControl) { .priority = 3 };
	softwareRenderer->oamDirty = 1;
	softwareRenderer->oamMax = 0;

	softwareRenderer->mosaic = 0;
	softwareRenderer->stereo = false;
	softwareRenderer->nextY = 0;

	softwareRenderer->objOffsetX = 0;
	softwareRenderer->objOffsetY = 0;

	memset(softwareRenderer->scanlineDirty, 0xFFFFFFFF, sizeof(softwareRenderer->scanlineDirty));
	memset(softwareRenderer->cache, 0, sizeof(softwareRenderer->cache));
	memset(softwareRenderer->nextIo, 0, sizeof(softwareRenderer->nextIo));

	softwareRenderer->lastHighlightAmount = 0;

	for (i = 0; i < 4; ++i) {
		struct GBAVideoSoftwareBackground* bg = &softwareRenderer->bg[i];
		memset(bg, 0, sizeof(*bg));
		bg->index = i;
		bg->dx = 256;
		bg->dmy = 256;
		bg->yCache = -1;
	}
}

static void GBAVideoSoftwareRendererDeinit(struct GBAVideoRenderer* renderer) {
	struct GBAVideoSoftwareRenderer* softwareRenderer = (struct GBAVideoSoftwareRenderer*) renderer;
	UNUSED(softwareRenderer);
}

static uint32_t GBAVideoSoftwareRendererId(const struct GBAVideoRenderer* renderer) {
	UNUSED(renderer);
	return SOFTWARE_MAGIC;
}

static bool GBAVideoSoftwareRendererLoadState(struct GBAVideoRenderer* renderer, const void* state, size_t size) {
	UNUSED(renderer);
	UNUSED(state);
	UNUSED(size);
	// TODO
	return false;
}

static void GBAVideoSoftwareRendererSaveState(struct GBAVideoRenderer* renderer, void** state, size_t* size) {
	UNUSED(renderer);
	*state = NULL;
	*size = 0;
	// TODO
}

static uint16_t GBAVideoSoftwareRendererWriteVideoRegister(struct GBAVideoRenderer* renderer, uint32_t address, uint16_t value) {
	struct GBAVideoSoftwareRenderer* softwareRenderer = (struct GBAVideoSoftwareRenderer*) renderer;
#ifdef __3DS__
	// The frontend's settings for the coming frame (gsFrameLatchEncode),
	// applied whole on the last of them.
	if (address >= GS_LATCH_REG && address < GS_LATCH_REG + 8) {
		gsLatchRegs[(address - GS_LATCH_REG) >> 1] = value;
		if (address == GS_LATCH_REG + 6) {
			_gsLatchApply(gsLatchRegs);
			gsLatched = true;
		}
		return value;
	}
#endif
	if (renderer->cache) {
		GBAVideoCacheWriteVideoRegister(renderer->cache, address, value);
	}

	switch (address) {
	case GBA_REG_DISPCNT:
		value &= 0xFFF7;
		softwareRenderer->dispcnt = value;
		GBAVideoSoftwareRendererUpdateDISPCNT(softwareRenderer);
		break;
	case GBA_REG_STEREOCNT:
		softwareRenderer->stereo = value & 1;
		break;
	case GBA_REG_BG0CNT:
		value &= 0xDFFF;
		GBAVideoSoftwareRendererWriteBGCNT(softwareRenderer, &softwareRenderer->bg[0], value);
		break;
	case GBA_REG_BG1CNT:
		value &= 0xDFFF;
		GBAVideoSoftwareRendererWriteBGCNT(softwareRenderer, &softwareRenderer->bg[1], value);
		break;
	case GBA_REG_BG2CNT:
		value &= 0xFFFF;
		GBAVideoSoftwareRendererWriteBGCNT(softwareRenderer, &softwareRenderer->bg[2], value);
		break;
	case GBA_REG_BG3CNT:
		value &= 0xFFFF;
		GBAVideoSoftwareRendererWriteBGCNT(softwareRenderer, &softwareRenderer->bg[3], value);
		break;
	case GBA_REG_BG0HOFS:
		value &= 0x01FF;
		softwareRenderer->bg[0].x = value;
		break;
	case GBA_REG_BG0VOFS:
		value &= 0x01FF;
		softwareRenderer->bg[0].y = value;
		break;
	case GBA_REG_BG1HOFS:
		value &= 0x01FF;
		softwareRenderer->bg[1].x = value;
		break;
	case GBA_REG_BG1VOFS:
		value &= 0x01FF;
		softwareRenderer->bg[1].y = value;
		break;
	case GBA_REG_BG2HOFS:
		value &= 0x01FF;
		softwareRenderer->bg[2].x = value;
		break;
	case GBA_REG_BG2VOFS:
		value &= 0x01FF;
		softwareRenderer->bg[2].y = value;
		break;
	case GBA_REG_BG3HOFS:
		value &= 0x01FF;
		softwareRenderer->bg[3].x = value;
		break;
	case GBA_REG_BG3VOFS:
		value &= 0x01FF;
		softwareRenderer->bg[3].y = value;
		break;
	case GBA_REG_BG2PA:
		softwareRenderer->bg[2].dx = value;
		break;
	case GBA_REG_BG2PB:
		softwareRenderer->bg[2].dmx = value;
		break;
	case GBA_REG_BG2PC:
		softwareRenderer->bg[2].dy = value;
		break;
	case GBA_REG_BG2PD:
		softwareRenderer->bg[2].dmy = value;
		break;
	case GBA_REG_BG2X_LO:
		GBAVideoSoftwareRendererWriteBGX_LO(&softwareRenderer->bg[2], value);
		if (softwareRenderer->bg[2].sx != softwareRenderer->cache[softwareRenderer->nextY].scale[0][0]) {
			DIRTY_SCANLINE(softwareRenderer, softwareRenderer->nextY);
		}
		break;
	case GBA_REG_BG2X_HI:
		GBAVideoSoftwareRendererWriteBGX_HI(&softwareRenderer->bg[2], value);
		if (softwareRenderer->bg[2].sx != softwareRenderer->cache[softwareRenderer->nextY].scale[0][0]) {
			DIRTY_SCANLINE(softwareRenderer, softwareRenderer->nextY);
		}
		break;
	case GBA_REG_BG2Y_LO:
		GBAVideoSoftwareRendererWriteBGY_LO(&softwareRenderer->bg[2], value);
		if (softwareRenderer->bg[2].sy != softwareRenderer->cache[softwareRenderer->nextY].scale[0][1]) {
			DIRTY_SCANLINE(softwareRenderer, softwareRenderer->nextY);
		}
		break;
	case GBA_REG_BG2Y_HI:
		GBAVideoSoftwareRendererWriteBGY_HI(&softwareRenderer->bg[2], value);
		if (softwareRenderer->bg[2].sy != softwareRenderer->cache[softwareRenderer->nextY].scale[0][1]) {
			DIRTY_SCANLINE(softwareRenderer, softwareRenderer->nextY);
		}
		break;
	case GBA_REG_BG3PA:
		softwareRenderer->bg[3].dx = value;
		break;
	case GBA_REG_BG3PB:
		softwareRenderer->bg[3].dmx = value;
		break;
	case GBA_REG_BG3PC:
		softwareRenderer->bg[3].dy = value;
		break;
	case GBA_REG_BG3PD:
		softwareRenderer->bg[3].dmy = value;
		break;
	case GBA_REG_BG3X_LO:
		GBAVideoSoftwareRendererWriteBGX_LO(&softwareRenderer->bg[3], value);
		if (softwareRenderer->bg[3].sx != softwareRenderer->cache[softwareRenderer->nextY].scale[1][0]) {
			DIRTY_SCANLINE(softwareRenderer, softwareRenderer->nextY);
		}
		break;
	case GBA_REG_BG3X_HI:
		GBAVideoSoftwareRendererWriteBGX_HI(&softwareRenderer->bg[3], value);
		if (softwareRenderer->bg[3].sx != softwareRenderer->cache[softwareRenderer->nextY].scale[1][0]) {
			DIRTY_SCANLINE(softwareRenderer, softwareRenderer->nextY);
		}
		break;
	case GBA_REG_BG3Y_LO:
		GBAVideoSoftwareRendererWriteBGY_LO(&softwareRenderer->bg[3], value);
		if (softwareRenderer->bg[3].sy != softwareRenderer->cache[softwareRenderer->nextY].scale[1][1]) {
			DIRTY_SCANLINE(softwareRenderer, softwareRenderer->nextY);
		}
		break;
	case GBA_REG_BG3Y_HI:
		GBAVideoSoftwareRendererWriteBGY_HI(&softwareRenderer->bg[3], value);
		if (softwareRenderer->bg[3].sy != softwareRenderer->cache[softwareRenderer->nextY].scale[1][1]) {
			DIRTY_SCANLINE(softwareRenderer, softwareRenderer->nextY);
		}
		break;
	case GBA_REG_BLDCNT:
		GBAVideoSoftwareRendererWriteBLDCNT(softwareRenderer, value);
		value &= 0x3FFF;
		break;
	case GBA_REG_BLDALPHA:
		softwareRenderer->blda = value & 0x1F;
		if (softwareRenderer->blda > 0x10) {
			softwareRenderer->blda = 0x10;
		}
		softwareRenderer->bldb = (value >> 8) & 0x1F;
		if (softwareRenderer->bldb > 0x10) {
			softwareRenderer->bldb = 0x10;
		}
		value &= 0x1F1F;
		break;
	case GBA_REG_BLDY:
		value &= 0x1F;
		if (value > 0x10) {
			value = 0x10;
		}
		if (softwareRenderer->bldy != value) {
			softwareRenderer->bldy = value;
			softwareRenderer->blendDirty = true;
		}
		break;
	case GBA_REG_WIN0H:
		softwareRenderer->winN[0].h.end = value;
		softwareRenderer->winN[0].h.start = value >> 8;
		if (softwareRenderer->winN[0].h.start > GBA_VIDEO_HORIZONTAL_PIXELS && softwareRenderer->winN[0].h.start > softwareRenderer->winN[0].h.end) {
			softwareRenderer->winN[0].h.start = 0;
		}
		if (softwareRenderer->winN[0].h.end > GBA_VIDEO_HORIZONTAL_PIXELS) {
			softwareRenderer->winN[0].h.end = GBA_VIDEO_HORIZONTAL_PIXELS;
			if (softwareRenderer->winN[0].h.start > GBA_VIDEO_HORIZONTAL_PIXELS) {
				softwareRenderer->winN[0].h.start = GBA_VIDEO_HORIZONTAL_PIXELS;
			}
		}
		break;
	case GBA_REG_WIN1H:
		softwareRenderer->winN[1].h.end = value;
		softwareRenderer->winN[1].h.start = value >> 8;
		if (softwareRenderer->winN[1].h.start > GBA_VIDEO_HORIZONTAL_PIXELS && softwareRenderer->winN[1].h.start > softwareRenderer->winN[1].h.end) {
			softwareRenderer->winN[1].h.start = 0;
		}
		if (softwareRenderer->winN[1].h.end > GBA_VIDEO_HORIZONTAL_PIXELS) {
			softwareRenderer->winN[1].h.end = GBA_VIDEO_HORIZONTAL_PIXELS;
			if (softwareRenderer->winN[1].h.start > GBA_VIDEO_HORIZONTAL_PIXELS) {
				softwareRenderer->winN[1].h.start = GBA_VIDEO_HORIZONTAL_PIXELS;
			}
		}
		break;
	case GBA_REG_WIN0V:
		softwareRenderer->winN[0].v.end = value;
		softwareRenderer->winN[0].v.start = value >> 8;
		break;
	case GBA_REG_WIN1V:
		softwareRenderer->winN[1].v.end = value;
		softwareRenderer->winN[1].v.start = value >> 8;
		break;
	case GBA_REG_WININ:
		value &= 0x3F3F;
		softwareRenderer->winN[0].control.packed = value;
		softwareRenderer->winN[1].control.packed = value >> 8;
		break;
	case GBA_REG_WINOUT:
		value &= 0x3F3F;
		softwareRenderer->winout.packed = value;
		softwareRenderer->objwin.packed = value >> 8;
		break;
	case GBA_REG_MOSAIC:
		softwareRenderer->mosaic = value;
		break;
	default:
		mLOG(GBA_VIDEO, GAME_ERROR, "Invalid video register: 0x%03X", address);
	}
	softwareRenderer->nextIo[address >> 1] = value;
	if (softwareRenderer->cache[softwareRenderer->nextY].io[address >> 1] != value) {
		softwareRenderer->cache[softwareRenderer->nextY].io[address >> 1] = value;
		DIRTY_SCANLINE(softwareRenderer, softwareRenderer->nextY);
	}
	return value;
}

static void GBAVideoSoftwareRendererWriteVRAM(struct GBAVideoRenderer* renderer, uint32_t address) {
	struct GBAVideoSoftwareRenderer* softwareRenderer = (struct GBAVideoSoftwareRenderer*) renderer;
	if (renderer->cache) {
		mCacheSetWriteVRAM(renderer->cache, address);
	}
	memset(softwareRenderer->scanlineDirty, 0xFFFFFFFF, sizeof(softwareRenderer->scanlineDirty));
	softwareRenderer->bg[0].yCache = -1;
	softwareRenderer->bg[1].yCache = -1;
	softwareRenderer->bg[2].yCache = -1;
	softwareRenderer->bg[3].yCache = -1;
#ifdef __3DS__
	// BG0's map changed: the windows have to be found again (mid-frame too).
	if (address - softwareRenderer->bg[0].screenBase < 0x800) {
		gsBg0MapDirty = true;
		++gsBg0MapWrites;
#ifdef GS_PERF_LOG
		if (softwareRenderer->nextY > 0) {
			gsUiTraceBg0Mid = 1;
		}
#endif
	}
#endif
}

static void GBAVideoSoftwareRendererWriteOAM(struct GBAVideoRenderer* renderer, uint32_t oam) {
	struct GBAVideoSoftwareRenderer* softwareRenderer = (struct GBAVideoSoftwareRenderer*) renderer;
	UNUSED(oam);
	softwareRenderer->oamDirty = 1;
	memset(softwareRenderer->scanlineDirty, 0xFFFFFFFF, sizeof(softwareRenderer->scanlineDirty));
#ifdef GS_PERF_LOG
	if (softwareRenderer->nextY > 0) {
		gsUiTraceOamMid = 1;
	}
#endif
}

static void GBAVideoSoftwareRendererWritePalette(struct GBAVideoRenderer* renderer, uint32_t address, uint16_t value) {
	struct GBAVideoSoftwareRenderer* softwareRenderer = (struct GBAVideoSoftwareRenderer*) renderer;
#ifdef __3DS__
	const mColor* lut = gsColorLut;
	mColor color = lut ? lut[value & 0x7FFF] : mColorFrom555(value);
#else
	mColor color = mColorFrom555(value);
#endif
	softwareRenderer->normalPalette[address >> 1] = color;
	if (softwareRenderer->blendEffect == BLEND_BRIGHTEN) {
		softwareRenderer->variantPalette[address >> 1] = _brighten(color, softwareRenderer->bldy);
	} else if (softwareRenderer->blendEffect == BLEND_DARKEN) {
		softwareRenderer->variantPalette[address >> 1] = _darken(color, softwareRenderer->bldy);
	}
	int highlightAmount = renderer->highlightAmount >> 4;
	if (highlightAmount) {
		softwareRenderer->highlightPalette[address >> 1] = mColorMix5Bit(0x10 - highlightAmount, softwareRenderer->normalPalette[address >> 1], highlightAmount, renderer->highlightColor);
		softwareRenderer->highlightVariantPalette[address >> 1] = mColorMix5Bit(0x10 - highlightAmount, softwareRenderer->variantPalette[address >> 1], highlightAmount, renderer->highlightColor);
	} else {
		softwareRenderer->highlightPalette[address >> 1] = softwareRenderer->normalPalette[address >> 1];
		softwareRenderer->highlightVariantPalette[address >> 1] = softwareRenderer->variantPalette[address >> 1];
	}
	if (renderer->cache) {
		mCacheSetWritePalette(renderer->cache, address >> 1, color);
	}
	memset(softwareRenderer->scanlineDirty, 0xFFFFFFFF, sizeof(softwareRenderer->scanlineDirty));
}

static void _breakWindow(struct GBAVideoSoftwareRenderer* softwareRenderer, struct WindowN* win) {
	if (win->h.end > GBA_VIDEO_HORIZONTAL_PIXELS || win->h.end < win->h.start) {
		struct WindowN splits[2] = { *win, *win };
		splits[0].h.start = 0;
		splits[1].h.end = GBA_VIDEO_HORIZONTAL_PIXELS;
		_breakWindowInner(softwareRenderer, &splits[0]);
		_breakWindowInner(softwareRenderer, &splits[1]);
	} else {
		_breakWindowInner(softwareRenderer, win);
	}
}

static void _breakWindowInner(struct GBAVideoSoftwareRenderer* softwareRenderer, struct WindowN* win) {
	int activeWindow;
	int startX = 0;
	if (win->h.end > 0) {
		for (activeWindow = 0; activeWindow < softwareRenderer->nWindows; ++activeWindow) {
			if (win->h.start < softwareRenderer->windows[activeWindow].endX) {
				// Insert a window before the end of the active window
				struct Window oldWindow = softwareRenderer->windows[activeWindow];
				if (win->h.start > startX) {
					// And after the start of the active window
					int nextWindow = softwareRenderer->nWindows;
					++softwareRenderer->nWindows;
					for (; nextWindow > activeWindow; --nextWindow) {
						softwareRenderer->windows[nextWindow] = softwareRenderer->windows[nextWindow - 1];
					}
					softwareRenderer->windows[activeWindow].endX = win->h.start;
					++activeWindow;
				}
				softwareRenderer->windows[activeWindow].control = win->control;
				softwareRenderer->windows[activeWindow].endX = win->h.end;
				if (win->h.end >= oldWindow.endX) {
					// Trim off extra windows we've overwritten
					for (++activeWindow; softwareRenderer->nWindows > activeWindow + 1 && win->h.end >= softwareRenderer->windows[activeWindow].endX; ++activeWindow) {
						if (VIDEO_CHECKS && activeWindow >= MAX_WINDOW) {
							mLOG(GBA_VIDEO, FATAL, "Out of bounds window write will occur");
							return;
						}
						softwareRenderer->windows[activeWindow] = softwareRenderer->windows[activeWindow + 1];
						--softwareRenderer->nWindows;
					}
				} else {
					++activeWindow;
					int nextWindow = softwareRenderer->nWindows;
					++softwareRenderer->nWindows;
					for (; nextWindow > activeWindow; --nextWindow) {
						softwareRenderer->windows[nextWindow] = softwareRenderer->windows[nextWindow - 1];
					}
					softwareRenderer->windows[activeWindow] = oldWindow;
				}
				break;
			}
			startX = softwareRenderer->windows[activeWindow].endX;
		}
	}
#ifdef DEBUG
	if (softwareRenderer->nWindows > MAX_WINDOW) {
		mLOG(GBA_VIDEO, FATAL, "Out of bounds window write occurred!");
	}
#endif
}

// Whether the line can have pixels flagged as a first target: its sprites'
// (forceTarget1, known once they're drawn) or an alpha-blended background's.
static bool _gsAnyTarget1(const struct GBAVideoSoftwareRenderer* renderer) {
	return renderer->forceTarget1 || ((renderer->blendEffect == BLEND_ALPHA || GS_EXP(0x10)) &&
	       (renderer->bg[0].target1 || renderer->bg[1].target1 || renderer->bg[2].target1 || renderer->bg[3].target1)) ||
	       GS_EXP(0x10);
}

static bool _gsSemiIsPlain(const struct GBAVideoSoftwareRenderer* renderer) {
	if (renderer->blda != 0x10 || renderer->bldb || !renderer->target2Bd || GBARegisterDISPCNTIsObjwinEnable(renderer->dispcnt)) {
		return false;
	}
	int i;
	for (i = 0; i < 4; ++i) {
		if (renderer->bg[i].enabled && !renderer->bg[i].target2) {
			return false;
		}
	}
	return true;
}

static void GBAVideoSoftwareRendererPrepareWindow(struct GBAVideoSoftwareRenderer* renderer) {
	int objwinSlowPath = GBARegisterDISPCNTIsObjwinEnable(renderer->dispcnt);
	if (objwinSlowPath) {
		renderer->bg[0].objwinForceEnable = GBAWindowControlIsBg0Enable(renderer->objwin.packed) &&
		    GBAWindowControlIsBg0Enable(renderer->currentWindow.packed);
		renderer->bg[0].objwinOnly = !GBAWindowControlIsBg0Enable(renderer->objwin.packed);
		renderer->bg[1].objwinForceEnable = GBAWindowControlIsBg1Enable(renderer->objwin.packed) &&
		    GBAWindowControlIsBg1Enable(renderer->currentWindow.packed);
		renderer->bg[1].objwinOnly = !GBAWindowControlIsBg1Enable(renderer->objwin.packed);
		renderer->bg[2].objwinForceEnable = GBAWindowControlIsBg2Enable(renderer->objwin.packed) &&
		    GBAWindowControlIsBg2Enable(renderer->currentWindow.packed);
		renderer->bg[2].objwinOnly = !GBAWindowControlIsBg2Enable(renderer->objwin.packed);
		renderer->bg[3].objwinForceEnable = GBAWindowControlIsBg3Enable(renderer->objwin.packed) &&
		    GBAWindowControlIsBg3Enable(renderer->currentWindow.packed);
		renderer->bg[3].objwinOnly = !GBAWindowControlIsBg3Enable(renderer->objwin.packed);
	}

	switch (GBARegisterDISPCNTGetMode(renderer->dispcnt)) {
	case 0:
		if (renderer->bg[0].enabled == ENABLED_MAX) {
			_updateFlags(renderer, &renderer->bg[0]);
		}
		if (renderer->bg[1].enabled == ENABLED_MAX) {
			_updateFlags(renderer, &renderer->bg[1]);
		}
		// Fall through
	case 2:
		if (renderer->bg[3].enabled == ENABLED_MAX) {
			_updateFlags(renderer, &renderer->bg[3]);
		}
		// Fall through
	case 3:
	case 4:
	case 5:
		if (renderer->bg[2].enabled == ENABLED_MAX) {
			_updateFlags(renderer, &renderer->bg[2]);
		}
		break;
	case 1:
		if (renderer->bg[0].enabled == ENABLED_MAX) {
			_updateFlags(renderer, &renderer->bg[0]);
		}
		if (renderer->bg[1].enabled == ENABLED_MAX) {
			_updateFlags(renderer, &renderer->bg[1]);
		}
		if (renderer->bg[2].enabled == ENABLED_MAX) {
			_updateFlags(renderer, &renderer->bg[2]);
		}
		break;
	}
}

#ifdef __3DS__
// Marks in gsBg0UiMask the BG0 map cells that belong to a window: tiles in
// palette 15 and the non-empty tiles joined to them (4-neighbours, so the
// numbers and bars inside a window); a Psynergy effect off on its own
// isn't. BG0 is a 32x32 map in Golden Sun.
static void _gsBg0FindWindows(struct GBAVideoSoftwareRenderer* renderer) {
	const uint16_t* map = &renderer->d.vram[renderer->bg[0].screenBase >> 1];
	static uint16_t stack[32 * 32];
	int sp = 0;
	int i;
	for (i = 0; i < 32 * 32; ++i) {
		gsBg0UiMask[i] = (map[i] & 0x3FF) && (map[i] >> 12) == 15;
		if (gsBg0UiMask[i]) {
			stack[sp++] = i;
		}
	}
	while (sp) {
		int c = stack[--sp];
		int cx = c & 31;
		int cy = c >> 5;
		int n[4] = { cx > 0 ? c - 1 : -1, cx < 31 ? c + 1 : -1, cy > 0 ? c - 32 : -1, cy < 31 ? c + 32 : -1 };
		int k;
		for (k = 0; k < 4; ++k) {
			if (n[k] >= 0 && !gsBg0UiMask[n[k]] && (map[n[k]] & 0x3FF)) {
				gsBg0UiMask[n[k]] = 1;
				stack[sp++] = n[k];
			}
		}
	}
}

// Whether screen pixel (x, y) is on one of Golden Sun's windows (BG0 is a
// 256x256 map there).
static bool _gsBg0Window(struct GBAVideoSoftwareRenderer* renderer, int x, int y) {
	const struct GBAVideoSoftwareBackground* bg = &renderer->bg[0];
	if (bg->size) {
		return true;
	}
	int gx = (x + bg->x) & 0xFF;
	int gy = (y + bg->y) & 0xFF;
	return gsBg0UiMask[(gy >> 3) * 32 + (gx >> 3)];
}

// BG0 tiles on screen tile row `row` (0-19), counting its scroll rounded
// to the nearest row: hits shake the screen a few pixels either way, and
// at -2 the plain row would be the one above (a message went down).
static int _gsBg0RowTiles(struct GBAVideoSoftwareRenderer* renderer, int row) {
	const struct GBAVideoSoftwareBackground* bg0 = &renderer->bg[0];
	const uint16_t* map = &renderer->d.vram[(bg0->screenBase >> 1) + ((((bg0->y + 4) >> 3) + row) & 31) * 32];
	int n = 0;
	int tx;
	for (tx = 0; tx < 30; ++tx) {
		n += (map[(tx + (bg0->x >> 3)) & 31] & 0x3FF) != 0;
	}
	return n;
}

// This line's BG1 is the battle command icon row (UI), not an effect.
static bool gsBtIconBg1Now = false;
// The target name strip is up: BG0 tile rows 13-14 across the screen with
// rows 12 and 15 empty (enemy and ally targeting dumps; a list or its
// description, even half drawn, fills more). Cached per BG0 map write.
static bool _gsBtTargetStrip(struct GBAVideoSoftwareRenderer* renderer) {
	static uint32_t cachedWrites = ~0u;
	static uint32_t cachedScroll = ~0u;
	static bool cached = false;
	const struct GBAVideoSoftwareBackground* bg0 = &renderer->bg[0];
	uint32_t scroll = ((uint32_t) bg0->x << 16) | bg0->y | (bg0->screenBase << 4);
	if (cachedWrites != gsBg0MapWrites || cachedScroll != scroll) {
		cachedWrites = gsBg0MapWrites;
		cachedScroll = scroll;
		cached = _gsBg0RowTiles(renderer, 13) >= 28 && _gsBg0RowTiles(renderer, 14) >= 28 &&
		         _gsBg0RowTiles(renderer, 12) == 0 && _gsBg0RowTiles(renderer, 15) == 0;
	}
	return cached;
}

// A battle message is up: something on BG0 row 16 with row 15 empty (lists
// fill both) and no targeting name strip. Cached per BG0 map write and
// scroll.
// Bit 0: that; bit 1: rows 17-19 full (>= 28 tiles) with rows 15-16 empty
// and no name strip, a message box drawn bottom first (the caller rules
// out targeting by BG1's priority).
static int _gsBtMessageUp(struct GBAVideoSoftwareRenderer* renderer) {
	static uint32_t cachedWrites = ~0u;
	static uint32_t cachedScroll = ~0u;
	static int cached = 0;
	const struct GBAVideoSoftwareBackground* bg0 = &renderer->bg[0];
	uint32_t scroll = ((uint32_t) bg0->x << 16) | bg0->y | (bg0->screenBase << 4);
	if (cachedWrites == gsBg0MapWrites && cachedScroll == scroll) {
		return cached;
	}
	cachedWrites = gsBg0MapWrites;
	cachedScroll = scroll;
	cached = false;
	// Command panels ("Luchar", the command bar) and targeting only use rows
	// 17-19, with all kinds of widths: row 16 is what tells a message.
	cached = 0;
	if (_gsBg0RowTiles(renderer, 15) || _gsBtTargetStrip(renderer)) {
		return cached;
	}
	// A list closing clears row 15 before its middle (residue log): a
	// message has nothing in rows 4-14.
	int row;
	for (row = 4; row <= 14; ++row) {
		if (_gsBg0RowTiles(renderer, row)) {
			return cached;
		}
	}
	if (_gsBg0RowTiles(renderer, 16) > 0) {
		cached = 1;
	} else if (_gsBg0RowTiles(renderer, 17) >= 28 && _gsBg0RowTiles(renderer, 18) >= 28 &&
	           _gsBg0RowTiles(renderer, 19) >= 28) {
		cached = 2;
	}
	return cached;
}

// Whether a window is up at all: at least 4 such 8x8 cells on screen.
static bool _gsBg0WindowUp(struct GBAVideoSoftwareRenderer* renderer) {
	if (!renderer->bg[0].enabled) {
		return false;
	}
	int n = 0;
	int x, y;
	for (y = 0; y < GBA_VIDEO_VERTICAL_PIXELS; y += 8) {
		for (x = 0; x < GBA_VIDEO_HORIZONTAL_PIXELS; x += 8) {
			n += _gsBg0Window(renderer, x, y);
			if (n >= 4) {
				return true;
			}
		}
	}
	return false;
}

// Whether pixel (lx, ly) of a non-affine sprite's w x h box is opaque
// (colour 0 is transparent), from OBJ VRAM as the hardware fetches it.
static bool _gsObjOpaque(const struct GBAVideoSoftwareRenderer* renderer, const struct GBAObj* obj, int w, int h, int lx,
                         int ly) {
	// (Affine sprites have no flips: those bits are the matrix index.)
	if (!GBAObjAttributesAIsTransformed(obj->a)) {
		if (GBAObjAttributesBIsHFlip(obj->b)) {
			lx = w - 1 - lx;
		}
		if (GBAObjAttributesBIsVFlip(obj->b)) {
			ly = h - 1 - ly;
		}
	}
	int bpp8 = GBAObjAttributesAIs256Color(obj->a);
	unsigned stride = GBARegisterDISPCNTIsObjCharacterMapping(renderer->dispcnt) ? (unsigned) (w >> 3) << bpp8 : 32;
	unsigned tile = GBAObjAttributesCGetTile(obj->c) + (ly >> 3) * stride + ((lx >> 3) << bpp8);
	const uint8_t* vram = (const uint8_t*) renderer->d.vram + 0x10000;
	if (bpp8) {
		return vram[(tile * 32 + (ly & 7) * 8 + (lx & 7)) & 0x7FFF] != 0;
	}
	uint8_t b = vram[(tile * 32 + (ly & 7) * 4 + ((lx & 7) >> 1)) & 0x7FFF];
	return ((lx & 1) ? b >> 4 : b & 0xF) != 0;
}

// The opaque pixels' bounding box within a non-affine sprite's box; false
// if it has none.
static bool _gsObjTightBox(const struct GBAVideoSoftwareRenderer* renderer, const struct GBAObj* obj, int w, int h,
                           int* lx0, int* ly0, int* lx1, int* ly1) {
	int minX = w, minY = h, maxX = -1, maxY = -1;
	int x, y;
	for (y = 0; y < h; ++y) {
		for (x = 0; x < w; ++x) {
			if (_gsObjOpaque(renderer, obj, w, h, x, y)) {
				if (x < minX) {
					minX = x;
				}
				if (x > maxX) {
					maxX = x;
				}
				if (minY == h) {
					minY = y;
				}
				maxY = y;
			}
		}
	}
	if (maxX < 0) {
		return false;
	}
	*lx0 = minX;
	*ly0 = minY;
	*lx1 = maxX + 1;
	*ly1 = maxY + 1;
	return true;
}

// Fills gsUiObjIsUi: priority-0 sprites, and outside battle only those
// whose drawn pixels' box touches a window cell (the prompt arrow hangs
// below its box's edge; a Psynergy hand away from the windows stays in the
// frame). The drawn pixels, not the sprite's box: Move's rings around Hans
// are big, mostly empty sprites whose boxes reached the "Mover" label under
// him, and went down with it, cut on top. True if any is UI.
static bool _gsUiClassifyObjs(struct GBAVideoSoftwareRenderer* renderer) {
	bool any = false;
	// Priority-0 candidates' boxes, for the second pass.
	static int16_t bx0[128], by0[128], bx1[128], by1[128];
	static bool cand[128];
	int i;
	// No window up: nothing touches one (and no sprite needs scanning).
	if (gsUiObjsByWindow && !_gsBg0WindowUp(renderer)) {
		memset(gsUiObjIsUi, 0, sizeof(gsUiObjIsUi));
		return false;
	}
	for (i = 0; i < 128; ++i) {
		struct GBAObj obj;
		LOAD_16LE(obj.a, 0, &renderer->d.oam->obj[i].a);
		LOAD_16LE(obj.b, 0, &renderer->d.oam->obj[i].b);
		LOAD_16LE(obj.c, 0, &renderer->d.oam->obj[i].c);
		gsUiObjIsUi[i] = false;
		cand[i] = false;
		if (GBAObjAttributesCGetPriority(obj.c) != 0 ||
		    (!GBAObjAttributesAIsTransformed(obj.a) && GBAObjAttributesAIsDisable(obj.a))) {
			continue;
		}
		int w = GBAVideoObjSizes[GBAObjAttributesAGetShape(obj.a) * 4 + GBAObjAttributesBGetSize(obj.b)][0];
		int h = GBAVideoObjSizes[GBAObjAttributesAGetShape(obj.a) * 4 + GBAObjAttributesBGetSize(obj.b)][1];
		if (GBAObjAttributesAIsTransformed(obj.a)) {
			w <<= GBAObjAttributesAGetDoubleSize(obj.a);
			h <<= GBAObjAttributesAGetDoubleSize(obj.a);
		}
		if (!gsUiObjsByWindow) {
			// In battle (no list up: layout 3 sends every line down) a
			// sprite is UI only when it lies wholly in a UI band: the panel
			// and messages (y >= 119) or the HUD (y < 32). A summon's body
			// is priority-0 sprites too (Boreal's 3x3 grid down to y 142,
			// across the message lines) and stays whole on top.
			if (!gsUiNeedWindow && gsUiLayout && gsUiLayout != 3) {
				int by = GBAObjAttributesAGetY(obj.a);
				if (by + h > 256) {
					by -= 256;
				}
				gsUiObjIsUi[i] = by >= 119 || by + h <= 32;
				any |= gsUiObjIsUi[i];
				continue;
			}
			gsUiObjIsUi[i] = true;
			continue;
		}
		int x0 = (int32_t) ((uint32_t) GBAObjAttributesBGetX(obj.b) << 23) >> 23;
		int y0 = GBAObjAttributesAGetY(obj.a);
		if (y0 + h > 256) {
			y0 -= 256;
		}
		if (!GBAObjAttributesAIsTransformed(obj.a)) {
			int lx0, ly0, lx1, ly1;
			if (!_gsObjTightBox(renderer, &obj, w, h, &lx0, &ly0, &lx1, &ly1)) {
				continue;
			}
			x0 += lx0;
			y0 += ly0;
			w = lx1 - lx0;
			h = ly1 - ly0;
		} else {
			// Affine (Move's rings): the texture's opaque box, its corners
			// taken to the screen through the inverse matrix, within the
			// (double-size) box. The hardware samples texel
			// M * (pixel - box centre) / 256 + texture centre.
			int tw = w >> GBAObjAttributesAGetDoubleSize(obj.a);
			int th = h >> GBAObjAttributesAGetDoubleSize(obj.a);
			int lx0, ly0, lx1, ly1;
			if (!_gsObjTightBox(renderer, &obj, tw, th, &lx0, &ly0, &lx1, &ly1)) {
				continue;
			}
			const struct GBAOAMMatrix* m = &renderer->d.oam->mat[GBAObjAttributesBGetMatIndex(obj.b)];
			float det = (float) m->a * m->d - (float) m->b * m->c;
			if (det != 0) {
				float cu[4] = { lx0 - tw / 2.0f, lx1 - tw / 2.0f, lx0 - tw / 2.0f, lx1 - tw / 2.0f };
				float cv[4] = { ly0 - th / 2.0f, ly0 - th / 2.0f, ly1 - th / 2.0f, ly1 - th / 2.0f };
				float minX = 1e9f, minY = 1e9f, maxX = -1e9f, maxY = -1e9f;
				int k;
				for (k = 0; k < 4; ++k) {
					float dx = 256.0f * (m->d * cu[k] - m->b * cv[k]) / det;
					float dy = 256.0f * (-m->c * cu[k] + m->a * cv[k]) / det;
					minX = dx < minX ? dx : minX;
					maxX = dx > maxX ? dx : maxX;
					minY = dy < minY ? dy : minY;
					maxY = dy > maxY ? dy : maxY;
				}
				int cx = x0 + w / 2;
				int cy = y0 + h / 2;
				int nx0 = cx + (int) floorf(minX) - 1;
				int ny0 = cy + (int) floorf(minY) - 1;
				int nx1 = cx + (int) ceilf(maxX) + 1;
				int ny1 = cy + (int) ceilf(maxY) + 1;
				nx0 = nx0 < x0 ? x0 : nx0;
				ny0 = ny0 < y0 ? y0 : ny0;
				nx1 = nx1 > x0 + w ? x0 + w : nx1;
				ny1 = ny1 > y0 + h ? y0 + h : ny1;
				if (nx1 <= nx0 || ny1 <= ny0) {
					continue;
				}
				x0 = nx0;
				y0 = ny0;
				w = nx1 - nx0;
				h = ny1 - ny0;
			}
		}
		cand[i] = true;
		bx0[i] = x0;
		by0[i] = y0;
		bx1[i] = x0 + w;
		by1[i] = y0 + h;
		// Its box, one pixel around, sampled every 8 pixels and at the far
		// edges (one sample per 8x8 cell it reaches).
		int xs[20], ys[20];
		int nx = 0, ny = 0;
		int v;
		for (v = x0 - 1; v < x0 + w; v += 8) {
			xs[nx++] = v;
		}
		xs[nx++] = x0 + w;
		for (v = y0 - 1; v < y0 + h; v += 8) {
			ys[ny++] = v;
		}
		ys[ny++] = y0 + h;
		int a, b;
		for (b = 0; b < ny && !gsUiObjIsUi[i]; ++b) {
			for (a = 0; a < nx; ++a) {
				if (xs[a] >= 0 && ys[b] >= 0 && xs[a] < GBA_VIDEO_HORIZONTAL_PIXELS && ys[b] < GBA_VIDEO_VERTICAL_PIXELS &&
				    _gsBg0Window(renderer, xs[a], ys[b])) {
					gsUiObjIsUi[i] = true;
					break;
				}
			}
		}
	}
	// Sprites touching a UI sprite are UI too: the field menu's icon row
	// beside its label window, before the menu flag is up (the frame the
	// menu opens).
	bool grew = gsUiObjsByWindow;
	while (grew) {
		grew = false;
		int j;
		for (i = 0; i < 128; ++i) {
			if (!cand[i] || gsUiObjIsUi[i]) {
				continue;
			}
			for (j = 0; j < 128; ++j) {
				if (gsUiObjIsUi[j] && bx0[i] <= bx1[j] + 1 && bx0[j] <= bx1[i] + 1 && by0[i] <= by1[j] + 1 &&
				    by0[j] <= by1[i] + 1) {
					gsUiObjIsUi[i] = true;
					grew = true;
					break;
				}
			}
		}
	}
	for (i = 0; i < 128 && !any; ++i) {
		any = gsUiObjIsUi[i];
	}
	return any;
}

// UI rows are composed again only when something they're made of changed:
// the settings they're drawn with, BG0's / BG1's map row there, those
// tiles' rows and palette banks (normal and variant), and the UI sprite
// pixels, kept per line as they are and compared. In battle every line is
// drawn every frame (the background moves) while the menus mostly stay.
#define GS_UI_ROW_CACHE 0
// ... but outside battle (layouts 0 and 3) the windows mostly stay put while
// the map moves: there, on the Old 3DS (main.c), the keys pay (the UI rows
// took ~16 ms of its render thread per drawn frame in a field scene).
bool gsUiRowCacheField = false;
#define GS_UI_KEY_WORDS 1100
static uint32_t gsUiKey[GBA_VIDEO_VERTICAL_PIXELS][GS_UI_KEY_WORDS];
static uint32_t gsUiKeyNew[GS_UI_KEY_WORDS];
#ifdef GS_PERF_LOG
unsigned gsUiCacheHits, gsUiCacheMisses, gsUiCacheMismatches;
// With sdmc:/3ds/mgba/uiverify.on: kept rows are composed anyway and
// checked (ui_cache.log).
static int gsUiCacheVerify = -1;
#endif

// One background's part of line y's key; -1 if it can't be keyed.
static int _gsUiKeyBg(const struct GBAVideoSoftwareRenderer* renderer, const struct GBAVideoSoftwareBackground* bg, int y,
                      uint32_t* key) {
	int n = 0;
	key[n++] = bg->enabled | (bg->priority << 8) | (bg->mosaic << 12) | (bg->multipalette << 13) | (bg->size << 14) |
	           (bg->target1 << 16) | (bg->target2 << 17) | (bg->highlight << 18) | (bg->index << 20);
	key[n++] = bg->charBase;
	key[n++] = bg->screenBase;
	key[n++] = bg->x | ((uint32_t) bg->y << 16);
	key[n++] = (uint32_t) bg->offsetX;
	key[n++] = (uint32_t) bg->offsetY;
	// As GBAVideoSoftwareRendererDrawBackgroundMode0 finds its tiles.
	if (bg->mosaic) {
		int mosaicV = GBAMosaicControlGetBgV(renderer->mosaic) + 1;
		y -= y % mosaicV;
	}
	int inY = y + bg->y - bg->offsetY;
	unsigned yBase = inY & 0xF8;
	if (bg->size == 2) {
		yBase += inY & 0x100;
	} else if (bg->size == 3) {
		yBase += (inY & 0x100) << 1;
	}
	yBase = (bg->screenBase >> 1) + (yBase << 2);
	int inX = (bg->x - bg->offsetX) & 0x1FF;
	const uint16_t* vram = renderer->d.vram;
	uint32_t banks = 0;
	int t;
	for (t = 0; t < 31; ++t) {
		int localX = ((inX & ~7) + t * 8) & 0x1FF;
		unsigned xBase = localX & 0xF8;
		if (bg->size & 1) {
			xBase += (localX & 0x100) << 5;
		}
		unsigned mapIndex = yBase + (xBase >> 3);
		if (mapIndex >= GBA_SIZE_VRAM / 2) {
			return -1;
		}
		uint16_t mapData = vram[mapIndex];
		int localY = inY & 7;
		if (GBA_TEXT_MAP_VFLIP(mapData)) {
			localY = 7 - localY;
		}
		key[n++] = mapData;
		uint32_t a = bg->multipalette ? bg->charBase + (GBA_TEXT_MAP_TILE(mapData) << 6) + (localY << 3)
		                              : bg->charBase + (GBA_TEXT_MAP_TILE(mapData) << 5) + (localY << 2);
		int words = bg->multipalette ? 2 : 1;
		if (a + words * 4 > GBA_SIZE_VRAM) {
			return -1;
		}
		key[n++] = vram[a >> 1] | ((uint32_t) vram[(a >> 1) + 1] << 16);
		if (words == 2) {
			key[n++] = vram[(a >> 1) + 2] | ((uint32_t) vram[(a >> 1) + 3] << 16);
		}
		banks |= 1 << GBA_TEXT_MAP_PALETTE(mapData);
	}
	// Palettes as they're drawn with (mColor is 16 bits here).
	int c;
	if (bg->multipalette) {
		for (c = 0; c < 256; c += 2) {
			key[n++] = renderer->normalPalette[c] | ((uint32_t) renderer->normalPalette[c + 1] << 16);
		}
		for (c = 0; c < 256; c += 2) {
			key[n++] = renderer->variantPalette[c] | ((uint32_t) renderer->variantPalette[c + 1] << 16);
		}
	} else {
		int b;
		for (b = 0; b < 16; ++b) {
			if (!(banks & (1 << b))) {
				continue;
			}
			for (c = b * 16; c < b * 16 + 16; c += 2) {
				key[n++] = renderer->normalPalette[c] | ((uint32_t) renderer->normalPalette[c + 1] << 16);
				key[n++] = renderer->variantPalette[c] | ((uint32_t) renderer->variantPalette[c + 1] << 16);
			}
		}
	}
	// Which of BG0's tiles are a window's (gsBg0PalSel 1).
	if (bg->index == 0 && gsUiNeedWindow) {
		memcpy(&key[n], &gsBg0UiMask[((inY >> 3) & 31) << 5], 32);
		n += 8;
	}
	return n;
}

// Line y's key into gsUiKeyNew: its word count, or -1 if not to be kept.
static int _gsUiRowKey(const struct GBAVideoSoftwareRenderer* renderer, int y, int uiSpriteLayers, bool withBgs, bool bg1) {
	extern uint16_t gsDialogHideMask;
	if (renderer->d.highlightAmount) {
		return -1;
	}
	uint32_t* key = gsUiKeyNew;
	int n = 0;
	bool drawBg1 = bg1 || (withBgs && gsUiWithBg1 && gsLatchCommands && gsBtIconBg1Now);
	key[n++] = withBgs | (bg1 << 1) | (drawBg1 << 2) | (uiSpriteLayers << 3) | (gsUiNeedWindow << 8) | (gsBg0AllUi << 9) |
	           (renderer->d.disableBG[0] << 10) | (renderer->d.disableBG[1] << 11) | (renderer->d.disableOBJ << 12) |
	           (renderer->d.disableOBJWIN << 13) | ((uint32_t) y << 16);
	key[n++] = renderer->dispcnt;
	key[n++] = renderer->mosaic;
	key[n++] = renderer->blendEffect | (renderer->target1Obj << 4) | (renderer->target2Obj << 5) | (renderer->target1Bd << 6) |
	           (renderer->target2Bd << 7) | ((uint32_t) gsDialogHideMask << 16);
	key[n++] = renderer->blda | ((uint32_t) renderer->bldb << 16);
	key[n++] = renderer->bldy;
	key[n++] = renderer->objwin.packed | ((uint32_t) (uint8_t) renderer->objwin.priority << 8) | (renderer->nWindows << 16);
	int w;
	for (w = 0; w < renderer->nWindows; ++w) {
		key[n++] = renderer->windows[w].endX | (renderer->windows[w].control.packed << 8) |
		           ((uint32_t) (uint8_t) renderer->windows[w].control.priority << 16);
	}
	int m;
	if (withBgs) {
		m = _gsUiKeyBg(renderer, &renderer->bg[0], y, &key[n]);
		if (m < 0) {
			return -1;
		}
		n += m;
	}
	if (drawBg1) {
		m = _gsUiKeyBg(renderer, &renderer->bg[1], y, &key[n]);
		if (m < 0) {
			return -1;
		}
		n += m;
	}
	if (uiSpriteLayers) {
		memcpy(&key[n], gsUiSpriteLayer, sizeof(gsUiSpriteLayer));
		n += GBA_VIDEO_HORIZONTAL_PIXELS;
	}
	return n;
}

// Composes line y's UI (BG0 + the priority-0 sprites set aside in
// gsUiSpriteLayer) alone into gsUiTexRows, after the frame's line is out.
// With `withBgs` off only the sprites (battle panel lines whose message
// stays on top); with `bg1` BG1 at whatever priority (battle panel: the
// command icon row, which slides in at priority 1 before going to 0).
static int gsUiSprX0, gsUiSprX1; // gsUiSpriteLayer's columns with sprites
static void _gsUiComposeRow(struct GBAVideoSoftwareRenderer* softwareRenderer, int y, int uiSpriteLayers, bool withBgs,
                            bool bg1) {
	extern uint16_t gsDialogBlendMask;
	const uint32_t blank = FLAG_UNWRITTEN | FLAG_PRIORITY | FLAG_IS_BACKGROUND;
	// Off: in battle the keys differed most frames (55% kept on the console)
	// and building them cost more than composing (ui 2.3 -> 4.1 ms).
	int keyLen = GS_UI_ROW_CACHE || (gsUiRowCacheField && (gsUiLayout == 0 || gsUiLayout == 3))
	                 ? _gsUiRowKey(softwareRenderer, y, uiSpriteLayers, withBgs, bg1)
	                 : -1;
	bool kept = keyLen > 0 && keyLen == gsUiKeyLen[y] && !memcmp(gsUiKey[y], gsUiKeyNew, keyLen * sizeof(uint32_t));
#ifdef GS_PERF_LOG
	if (gsUiCacheVerify < 0) {
		FILE* on = fopen("sdmc:/3ds/mgba/uiverify.on", "r");
		gsUiCacheVerify = on != NULL;
		if (on) {
			fclose(on);
		}
	}
	if (kept) {
		++gsUiCacheHits;
		if (gsUiCacheVerify) {
			kept = false;
		}
	} else {
		++gsUiCacheMisses;
	}
	bool verifying = !kept && gsUiCacheVerify && keyLen > 0 && keyLen == gsUiKeyLen[y] &&
	                 !memcmp(gsUiKey[y], gsUiKeyNew, keyLen * sizeof(uint32_t));
	static uint32_t lastReport;
	if (gsUiCacheVerify && gsFramesRendered - lastReport >= 300) {
		lastReport = gsFramesRendered;
		FILE* f = fopen("sdmc:/3ds/mgba/ui_cache.log", "a");
		if (f) {
			fprintf(f, "frame=%u kept=%u composed=%u mismatches=%u\n", (unsigned) gsFramesRendered, gsUiCacheHits,
			        gsUiCacheMisses, gsUiCacheMismatches);
			fclose(f);
		}
	}
#endif
	if (kept) {
		return;
	}
	if (keyLen > 0) {
		memcpy(gsUiKey[y], gsUiKeyNew, keyLen * sizeof(uint32_t));
		gsUiKeyLen[y] = keyLen;
	} else {
		gsUiKeyLen[y] = 0;
	}
	int x;
	for (x = 0; x < GBA_VIDEO_HORIZONTAL_PIXELS; ++x) {
		softwareRenderer->row[x] = blank;
	}
	if (uiSpriteLayers && gsUiSprX1 > gsUiSprX0) {
		memcpy(&softwareRenderer->spriteLayer[gsUiSprX0], &gsUiSpriteLayer[gsUiSprX0],
		       (gsUiSprX1 - gsUiSprX0) * sizeof(gsUiSpriteLayer[0]));
	}
	gsSprX0 = gsUiSprX0;
	gsSprX1 = gsUiSprX1;
	// Nothing below to mix with here: the window is drawn as it is.
	uint16_t blendMask = gsDialogBlendMask;
	gsDialogBlendMask = 0;
	int w;
	unsigned priority;
	softwareRenderer->end = 0;
	for (w = 0; w < softwareRenderer->nWindows; ++w) {
		softwareRenderer->start = softwareRenderer->end;
		softwareRenderer->end = softwareRenderer->windows[w].endX;
		softwareRenderer->currentWindow = softwareRenderer->windows[w].control;
		GBAVideoSoftwareRendererPrepareWindow(softwareRenderer);
		for (priority = 0; priority < 4; ++priority) {
			if (uiSpriteLayers & (1 << priority)) {
				GBAVideoSoftwareRendererPostprocessSprite(softwareRenderer, priority);
			}
			if (withBgs && TEST_LAYER_ENABLED(0) && GBARegisterDISPCNTGetMode(softwareRenderer->dispcnt) < 2) {
				// Outside battle only BG0's windows (the rest stays on top).
				gsBg0PalSel = gsUiNeedWindow ? 1 : 0;
				GBAVideoSoftwareRendererDrawBackgroundMode0(softwareRenderer, &softwareRenderer->bg[0], y);
				gsBg0PalSel = 0;
			}
			if ((bg1 || (withBgs && gsUiWithBg1 && gsLatchCommands && gsBtIconBg1Now && priority == 0)) && TEST_LAYER_ENABLED(1) &&
			    GBARegisterDISPCNTGetMode(softwareRenderer->dispcnt) < 2) {
				GBAVideoSoftwareRendererDrawBackgroundMode0(softwareRenderer, &softwareRenderer->bg[1], y);
			}
		}
	}
	gsDialogBlendMask = blendMask;
	uint16_t* out = &gsUiTexRows[y * 256];
	uint16_t used = 0;
	bool changed = false;
	for (x = 0; x < GBA_VIDEO_HORIZONTAL_PIXELS; ++x) {
		uint32_t px = softwareRenderer->row[x];
		uint16_t c = (uint16_t) px;
		uint16_t v = px == blank ? 0 : (uint16_t) ((c & 0xFFC0) | ((c & 0x1F) << 1) | 1);
		changed |= out[x] != v;
		out[x] = v;
		used |= v;
	}
	gsUiRowUsed[y] = used != 0;
	if (changed) {
		gsUiDirty = true;
	}
#ifdef GS_PERF_LOG
	// A row that would have been kept came out different: the key misses
	// something.
	if (verifying && changed) {
		if (gsUiCacheMismatches++ < 50) {
			FILE* f = fopen("sdmc:/3ds/mgba/ui_cache.log", "a");
			if (f) {
				fprintf(f, "mismatch frame=%u y=%d sprites=%d bgs=%d bg1=%d words=%d\n", (unsigned) gsFramesRendered, y,
				        uiSpriteLayers, withBgs, bg1, keyLen);
				fclose(f);
			}
		}
	}
#endif
}

// Line y's UI row changed some other way (cleared): no key for it.
static inline void _gsUiRowForget(int y) {
	gsUiKeyLen[y] = 0;
}
#endif

#ifdef __3DS__
// The stereo sprite layer's per-pixel loops, out of DrawScanline so their
// code doesn't depend on the rest of that function (they got slower when the
// 3D effects paths were added to it).

// A stereo line's sprite row (no mix): the sprite layer's pixels where the
// line's windows show sprites, as GBAVideoSoftwareRendererPostprocessSprite
// decides it: each window span's OBJ enable, or inside the OBJ window (its
// sprites mark row[] with FLAG_OBJWIN), the OBJ window's. The intro's sun is
// cut to the sky's window; without this its whole box showed.
static __attribute__((noinline)) void _gsStereoSpriteRow(struct GBAVideoSoftwareRenderer* softwareRenderer, int y) {
	uint16_t* out = &gsSpriteTexRows[y * 256];
	uint32_t used = 0;
	bool objwin = GBARegisterDISPCNTIsObjwinEnable(softwareRenderer->dispcnt);
	bool objwinObj = GBAWindowControlIsObjEnable(softwareRenderer->objwin.packed);
	int win = 0;
	int winEnd = softwareRenderer->windows[0].endX;
	bool winObj = GBAWindowControlIsObjEnable(softwareRenderer->windows[0].control.packed);
	int x0 = gsSprX0;
	int x1 = gsSprX1 > gsSprX0 ? gsSprX1 : gsSprX0;
	memset(out, 0, x0 * sizeof(uint16_t));
	memset(&out[x1], 0, (GBA_VIDEO_HORIZONTAL_PIXELS - x1) * sizeof(uint16_t));
	int sx;
	for (sx = x0; sx < x1; ++sx) {
		uint32_t px = softwareRenderer->spriteLayer[sx];
		softwareRenderer->spriteLayer[sx] = FLAG_UNWRITTEN;
		while (sx >= winEnd && win + 1 < softwareRenderer->nWindows) {
			++win;
			winEnd = softwareRenderer->windows[win].endX;
			winObj = GBAWindowControlIsObjEnable(softwareRenderer->windows[win].control.packed);
		}
		if (!(objwin && (softwareRenderer->row[sx] & FLAG_OBJWIN) ? objwinObj : winObj)) {
			px = FLAG_UNWRITTEN;
		}
		gsStereoPx[sx] = px;
		// mColor is R:11-15 G:5-10 B:0-4; RGBA5551 is R:11-15
		// G:6-10 B:1-5 A:0, so only blue moves (green's low bit
		// is dropped).
		uint16_t c = (uint16_t) px;
		uint16_t v = (px == FLAG_UNWRITTEN) ? 0 : (uint16_t) ((c & 0xFFC0) | ((c & 0x1F) << 1) | 1);
		out[sx] = v;
		used |= v;
	}
	gsSpriteRowUsed[y] = used != 0;
}

// The stereo layer is drawn over everything, so its sprite pixels that a
// background in front covers in the frame (priority number below the
// sprite's; a sprite wins ties) come off it: the intro's sun is a box of sky
// behind the clouds and the mountain. Called for each priority with sprites
// before its backgrounds are drawn: row[] then holds just the ones in front.
// (Not under an alpha-blended background, a cave's light glow: the sprite
// shows through it, so it keeps floating over it.)
static __attribute__((noinline)) void _gsStereoOcclude(struct GBAVideoSoftwareRenderer* softwareRenderer, int y,
                                                       unsigned priority) {
	uint16_t* out = &gsSpriteTexRows[y * 256];
	bool alpha = softwareRenderer->blendEffect == BLEND_ALPHA;
	int sx = softwareRenderer->start > gsSprX0 ? softwareRenderer->start : gsSprX0;
	int end = softwareRenderer->end < gsSprX1 ? softwareRenderer->end : gsSprX1;
	for (; sx < end; ++sx) {
		uint32_t top = softwareRenderer->row[sx];
		if ((top & FLAG_UNWRITTEN) != FLAG_UNWRITTEN && (gsStereoPx[sx] & FLAG_PRIORITY) >> OFFSET_PRIORITY == priority &&
		    !((top & FLAG_TARGET_1) && alpha)) {
			out[sx] = 0;
		}
	}
}

// The target's name (BG0 text over the battlers): with the frame's text
// under them, the sprite layer only had its letters cut out of the battler,
// so the name floated over a silhouette and lay flat beside it. The whole
// name goes up with the sprites instead: _gsNameTake takes what BG0 just
// drew on the line back off the frame (before[] is the row without it), and
// _gsNameRow puts it over the finished sprite row, except under a sprite in
// front of it (the target cursor).
static uint32_t gsNameBefore[GBA_VIDEO_HORIZONTAL_PIXELS];
static uint16_t gsNamePx[GBA_VIDEO_HORIZONTAL_PIXELS];

static __attribute__((noinline)) bool _gsNameLine(struct GBAVideoSoftwareRenderer* softwareRenderer, int y) {
	const struct GBAVideoSoftwareBackground* bg0 = &softwareRenderer->bg[0];
	const struct GBAVideoSoftwareBackground* bg1 = &softwareRenderer->bg[1];
	// Golden Sun's battle while targeting: BG1 set up as the command icon
	// row, at priority 3.
	if (!bg0->enabled || bg0->size || bg1->priority != 3 || bg1->screenBase != 31 * 0x800 || bg1->charBase ||
	    !bg1->multipalette || softwareRenderer->blendEffect == BLEND_ALPHA) {
		return false;
	}
	int row = (((y + bg0->y) >> 3) - ((bg0->y + 4) >> 3)) & 31;
	return row >= 13 && row <= 14 && _gsBtTargetStrip(softwareRenderer);
}

static __attribute__((noinline)) void _gsNameTake(struct GBAVideoSoftwareRenderer* softwareRenderer) {
	int sx;
	for (sx = softwareRenderer->start; sx < softwareRenderer->end; ++sx) {
		uint32_t px = softwareRenderer->row[sx];
		if (px != gsNameBefore[sx]) {
			gsNamePx[sx] = (uint16_t) ((px & 0xFFC0) | ((px & 0x1F) << 1) | 1);
			softwareRenderer->row[sx] = gsNameBefore[sx];
		}
	}
}

static __attribute__((noinline)) void _gsNameRow(struct GBAVideoSoftwareRenderer* softwareRenderer, int y, int sprX0,
                                                 int sprX1) {
	uint16_t* out = &gsSpriteTexRows[y * 256];
	unsigned priority = softwareRenderer->bg[0].priority;
	uint32_t used = 0;
	int sx;
	for (sx = 0; sx < GBA_VIDEO_HORIZONTAL_PIXELS; ++sx) {
		uint16_t v = gsNamePx[sx];
		if (!v || (sx >= sprX0 && sx < sprX1 && gsStereoPx[sx] != FLAG_UNWRITTEN &&
		           (gsStereoPx[sx] & FLAG_PRIORITY) >> OFFSET_PRIORITY <= priority)) {
			continue;
		}
		out[sx] = v;
		used = 1;
	}
	if (used) {
		gsSpriteRowUsed[y] = true;
	}
}

// A mix line's merge: gsMixA holds the line composed with the sprites,
// row[] without them. Outside [x0, x1) there is no sprite pixel and the row
// is still pass 1's. Floating effects (fx): whatever the effect layers and
// sprites change goes up as composed. Otherwise a sprite pixel that differs
// goes up composed when it is shown as it is (a character), or mixed in from
// a sprite colour that isn't near black (a flare, a ring, the sun itself;
// not the dark box it sits on, which only adds a faint tint). Where nothing
// goes up, the row takes the composed pixel.
static __attribute__((noinline)) void _gsStereoMixRow(struct GBAVideoSoftwareRenderer* softwareRenderer, int y, int x0,
                                                      int x1, bool fx) {
	uint16_t* out = &gsSpriteTexRows[y * 256];
	uint32_t used = 0;
	int sx;
	if (x1 > x0) {
		memset(out, 0, x0 * sizeof(uint16_t));
		memset(&out[x1], 0, (GBA_VIDEO_HORIZONTAL_PIXELS - x1) * sizeof(uint16_t));
	} else {
		memset(out, 0, GBA_VIDEO_HORIZONTAL_PIXELS * sizeof(uint16_t));
	}
	if (fx) {
		for (sx = x0; sx < x1; ++sx) {
			uint32_t a = gsMixA[sx];
			uint16_t ca = (uint16_t) a;
			uint16_t v = 0;
			if (ca != (uint16_t) softwareRenderer->row[sx]) {
				v = (uint16_t) ((ca & 0xFFC0) | ((ca & 0x1F) << 1) | 1);
			} else {
				softwareRenderer->row[sx] = a;
			}
			out[sx] = v;
			used |= v;
		}
	} else {
		for (sx = x0; sx < x1; ++sx) {
			uint32_t a = gsMixA[sx];
			uint16_t ca = (uint16_t) a;
			uint16_t v = 0;
			uint32_t s = gsStereoPx[sx];
			if (s != FLAG_UNWRITTEN && ca != (uint16_t) softwareRenderer->row[sx]) {
				uint16_t cs = (uint16_t) s;
				int lumS = (cs >> 11) + ((cs >> 6) & 31) + (cs & 31);
				if (ca == cs || lumS >= 12) {
					v = (uint16_t) ((ca & 0xFFC0) | ((ca & 0x1F) << 1) | 1);
				}
			}
			if (!v) {
				softwareRenderer->row[sx] = a;
			}
			out[sx] = v;
			used |= v;
		}
	}
	gsSpriteRowUsed[y] = used != 0;
}
#endif

static void _drawScanline(struct GBAVideoRenderer* renderer, int y) {
	struct GBAVideoSoftwareRenderer* softwareRenderer = (struct GBAVideoSoftwareRenderer*) renderer;
#if defined(__3DS__) && defined(GS_DIAGNOSTICS)
	u64 _rt0 = svcGetSystemTick();
#endif

	if (y == GBA_VIDEO_VERTICAL_PIXELS - 1) {
		softwareRenderer->nextY = 0;
	} else {
		softwareRenderer->nextY = y + 1;
	}

#if defined(__3DS__) && defined(GS_PERF_LOG)
	u64 gsRpT;
	GS_RP_T(gsRpT);
#endif
#ifdef __3DS__
	{
		// This frame's settings: sent ahead of its line 0 with threaded video,
		// taken here otherwise.
		if (y == 0) {
			if (!gsLatched) {
				uint16_t regs[4];
				gsFrameLatchEncode(regs);
				_gsLatchApply(regs);
			}
			gsLatched = false;
		}
		// Unchanged scanlines are skipped below, but whether sprites are split
		// out of the base frame (stereo) is decided per render -- so a toggle
		// would leave static lines in the old mode until something moved.
		static bool gsLastStripBaseSprites = false;
		if (y == 0 && gsStripNow != gsLastStripBaseSprites) {
			gsLastStripBaseSprites = gsStripNow;
			memset(softwareRenderer->scanlineDirty, 0xFFFFFFFF, sizeof(softwareRenderer->scanlineDirty));
		}
		// Same for the dialog box style (software-mode0.c), switched on and
		// off as menus open and close.
		extern uint16_t gsDialogHideMask;
		extern uint16_t gsDialogBlendMask;
		static uint32_t gsLastDialogMasks = 0;
		if (y == 0) {
			// Outside battle the split is on whenever the option is: window
			// tiles are taken off the top screen tile by tile, wherever and
			// whenever they show up. The UI picture is only composed while
			// there's something for it (a window, or UI sprites).
			if (gsUiNeedWindow && gsLatchHasRam) {
				// The menu flag as the game had it at this frame's line 0
				// (latched then). It used to be read here, a little after the
				// game ran the frame, and could already be down for the menu's
				// last frames (its HP box showed on top as it closed, on the
				// console): held up for 6 more frames, kept.
				static int menuHold;
				bool menu = gsLatchMenu;
				if (menu) {
					menuHold = 6;
				} else if (menuHold > 0) {
					--menuHold;
					menu = true;
				}
				// Only in the game proper (map ID 2 up): the intro, title and
				// start menu (0-1) have priority-0 sprites and stale RAM.
				bool inGame = gsLatchInGame;
				gsUiSplit = inGame && gsUiFieldMode && !gsUiMapScreen &&
				            (menu ? gsUiFieldMode >= 2 : gsUiFieldMode <= 2);
				gsUiObjsByWindow = !menu;
			}
			gsUiSplitFrame = gsUiSplit && gsUiTexRows;
			gsUiComposeFrame = false;
			// With a menu up all of BG0 is UI (no Psynergy cast then).
			gsBg0AllUi = gsUiNeedWindow && !gsUiObjsByWindow;
			if (gsUiSplitFrame && gsUiNeedWindow) {
				_gsBg0FindWindows(softwareRenderer);
				gsBg0MapDirty = false;
			}
			if (gsUiSplitFrame) {
				gsUiComposeFrame = _gsUiClassifyObjs(softwareRenderer) || !gsUiNeedWindow ||
				                   _gsBg0WindowUp(softwareRenderer);
			}
#ifdef GS_PERF_LOG
			if (gsUiNeedWindow && gsLatchHasRam) {
				// The previous frame's mid-frame writes go with it.
				struct GsUiTrace* prev = &gsUiTraceRing[gsUiTraceFrame & 63];
				prev->oamMid = gsUiTraceOamMid;
				prev->bg0Mid = gsUiTraceBg0Mid;
				gsUiTraceOamMid = gsUiTraceBg0Mid = 0;
				++gsUiTraceFrame;
				struct GsUiTrace* t = &gsUiTraceRing[gsUiTraceFrame & 63];
				memset(t, 0, sizeof(*t));
				t->frame = gsUiTraceFrame;
				t->menu = gsLatchMenuRaw;
				t->split = gsUiSplitFrame;
				t->byWindow = gsUiObjsByWindow;
				t->compose = gsUiComposeFrame;
				int k;
				for (k = 0; k < 128; ++k) {
					uint16_t a0 = softwareRenderer->d.oam->raw[k * 4];
					uint16_t a2 = softwareRenderer->d.oam->raw[k * 4 + 2];
					if ((a0 & 0x300) != 0x200 && !((a2 >> 10) & 3) && (a0 & 0xFF) < 160) {
						++t->prio0;
						t->ui += gsUiSplitFrame && gsUiObjIsUi[k];
					}
				}
				if (t->menu && !gsUiTraceMenu) {
					gsUiTraceLeft = 56;
				}
				gsUiTraceMenu = t->menu;
				if (gsUiTraceLeft && !--gsUiTraceLeft) {
					_gsUiTraceDump();
				}
			}
#endif
		} else if (gsBg0MapDirty && gsUiSplitFrame && gsUiNeedWindow) {
			// The game wrote BG0's map since: a window may have come in.
			_gsBg0FindWindows(softwareRenderer);
			gsBg0MapDirty = false;
			gsUiComposeFrame = gsUiComposeFrame || _gsBg0WindowUp(softwareRenderer);
		}
		uint32_t dialogMasks = ((uint32_t) gsDialogHideMask << 16) | gsDialogBlendMask |
		                       (gsUiSplitFrame ? 0x80000000 : 0) | ((uint32_t) gsUiLayout << 24);
		if (y == 0 && dialogMasks != gsLastDialogMasks) {
			gsLastDialogMasks = dialogMasks;
			memset(softwareRenderer->scanlineDirty, 0xFFFFFFFF, sizeof(softwareRenderer->scanlineDirty));
		}
	}
	GS_RP_ADD(GS_RP_UICHK, gsRpT);
#endif

#if defined(__3DS__) && defined(GS_PERF_LOG)
	GS_RP_T(gsRpT);
#endif
	bool dirty = softwareRenderer->scanlineDirty[y >> 5] & (1U << (y & 0x1F));
	if (memcmp(softwareRenderer->nextIo, softwareRenderer->cache[y].io, sizeof(softwareRenderer->nextIo))) {
		memcpy(softwareRenderer->cache[y].io, softwareRenderer->nextIo, sizeof(softwareRenderer->nextIo));
		dirty = true;
	}

	if (GBARegisterDISPCNTGetMode(softwareRenderer->dispcnt) != 0) {
		if (softwareRenderer->cache[y].scale[0][0] != softwareRenderer->bg[2].sx ||
		    softwareRenderer->cache[y].scale[0][1] != softwareRenderer->bg[2].sy ||
		    softwareRenderer->cache[y].scale[1][0] != softwareRenderer->bg[3].sx ||
		    softwareRenderer->cache[y].scale[1][1] != softwareRenderer->bg[3].sy) {
			dirty = true;
		}
	}
	softwareRenderer->cache[y].scale[0][0] = softwareRenderer->bg[2].sx;
	softwareRenderer->cache[y].scale[0][1] = softwareRenderer->bg[2].sy;
	softwareRenderer->cache[y].scale[1][0] = softwareRenderer->bg[3].sx;
	softwareRenderer->cache[y].scale[1][1] = softwareRenderer->bg[3].sy;

	GBAVideoSoftwareRendererStepWindow(softwareRenderer, y);
	if (softwareRenderer->cache[y].windowOn[0] != softwareRenderer->winN[0].on ||
	    softwareRenderer->cache[y].windowOn[1] != softwareRenderer->winN[1].on) {
		dirty = true;
	}
	softwareRenderer->cache[y].windowOn[0] = softwareRenderer->winN[0].on;
	softwareRenderer->cache[y].windowOn[1] = softwareRenderer->winN[1].on;

	if (!dirty) {
		if (GBARegisterDISPCNTGetMode(softwareRenderer->dispcnt) != 0) {
			if (softwareRenderer->bg[2].enabled == ENABLED_MAX) {
				softwareRenderer->bg[2].sx += softwareRenderer->bg[2].dmx;
				softwareRenderer->bg[2].sy += softwareRenderer->bg[2].dmy;
			}
			if (softwareRenderer->bg[3].enabled == ENABLED_MAX) {
				softwareRenderer->bg[3].sx += softwareRenderer->bg[3].dmx;
				softwareRenderer->bg[3].sy += softwareRenderer->bg[3].dmy;
			}
		}
		return;
	}

	CLEAN_SCANLINE(softwareRenderer, y);
#ifdef __3DS__
	gsRowFrame[y] = gsFramesRendered + 1;
#ifdef GS_PERF_LOG
	++gsRenderLines;
#endif
#endif

	mColor* row = &softwareRenderer->outputBuffer[softwareRenderer->outputBufferStride * y];
	if (GBARegisterDISPCNTIsForcedBlank(softwareRenderer->dispcnt)) {
		int x;
		for (x = 0; x < GBA_VIDEO_HORIZONTAL_PIXELS; ++x) {
			row[x] = M_COLOR_WHITE;
		}
#ifdef __3DS__
		// Otherwise the stereo sprite layer keeps the last real sprites for
		// this line and draws them floating over the blank screen.
		if (gsSpriteTexRows && gsSpriteRowUsed[y]) {
			memset(&gsSpriteTexRows[y * 256], 0, GBA_VIDEO_HORIZONTAL_PIXELS * sizeof(uint16_t));
			gsSpriteRowUsed[y] = false;
		}
		if (gsUiTexRows && gsUiRowUsed[y]) {
			memset(&gsUiTexRows[y * 256], 0, GBA_VIDEO_HORIZONTAL_PIXELS * sizeof(uint16_t));
			gsUiRowUsed[y] = false;
			_gsUiRowForget(y);
			gsUiDirty = true;
		}
#endif
		return;
	}

	GBAVideoSoftwareRendererPreprocessBuffer(softwareRenderer);
	softwareRenderer->spriteCyclesRemaining = GBARegisterDISPCNTIsHblankIntervalFree(softwareRenderer->dispcnt) ? OBJ_HBLANK_FREE_LENGTH : OBJ_LENGTH;
	int uiSpriteLayers = 0;
	gsSemiPlain = _gsSemiIsPlain(softwareRenderer) && !GS_EXP(0x10);
#ifdef __3DS__
	int gsOccludeLayers = 0;
#endif
#if defined(__3DS__) && defined(GS_PERF_LOG)
	GS_RP_ADD(GS_RP_PRE, gsRpT);
#endif
#ifdef __3DS__
	// Lines the split applies to. In battle (gsUiNeedWindow off): the HUD
	// always; every line while choosing commands, which this very line's
	// BG1 priority tells (0 then: the command icons; the Psynergy / Djinn
	// lists too), not a frame late; the bottom panel while targeting (BG1
	// back at 3, gsUiLayout 2) or with messages down too. The target cursor
	// and name in between stay on top.
	GS_RP_T(gsRpT);
	bool gsUiRow = gsUiRowSplit[y];
	// Battle, from this line's VRAM (the phase flag behind gsUiLayout lags
	// with threaded video): a message box is up when BG0's tile row 16 spans
	// the screen (the command and targeting panels start at row 17);
	// targeting is BG1 at priority 3 without one (its HP box and cursor in
	// the middle stay on top, not taken for a list).
	bool gsBtMessage = false;
	bool gsBtTargeting = false;
	// Attack effects use BG1 and priority-0 sprites too: the UI is only
	// what's there while its windows are: the HUD (BG0 tile row 1), the
	// bottom panel (row 17) and BG1 set up as the command icon row (screen
	// block 31, char block 0, 256 colors: BG1CNT 0x1F8x in every command /
	// message dump).
	bool gsBtHud = false;
	bool gsBtPanel = false;
	bool gsBtIconBg1 = false;
	bool gsBtList = false;
	if (!gsUiNeedWindow && gsUiLayout && softwareRenderer->bg[0].enabled && !softwareRenderer->bg[0].size) {
		// Anything on row 16 with row 15 empty: a message starts as just its
		// text ("¡Iván ataca!", a few tiles) before the row fills in. (The
		// lists fill row 16 too, but row 15 with it; command and targeting
		// panels leave row 16 empty.)
		const struct GBAVideoSoftwareBackground* bg1 = &softwareRenderer->bg[1];
		// Or a message box still being drawn: rows 17-19 full, row 16 not
		// yet (traced, BG1 at priority 1). Not at 3 (ally targeting fills
		// those rows) nor 0 (a command bar can fill them too: residue log).
		int message = _gsBtMessageUp(softwareRenderer);
		gsBtMessage = (message & 1) || ((message & 2) && bg1->priority == 1);
		gsBtHud = _gsBg0RowTiles(softwareRenderer, 1) > 0;
		gsBtPanel = gsBtMessage || _gsBg0RowTiles(softwareRenderer, 17) > 0;
		gsBtIconBg1 = bg1->screenBase == 31 * 0x800 && bg1->charBase == 0 && bg1->multipalette;
		gsBtTargeting = !gsBtMessage && bg1->priority == 3 && gsBtPanel && _gsBtTargetStrip(softwareRenderer);
		// A list up (BG1 at 3 then too): every line goes down.
		gsBtList = !gsBtMessage && gsBtPanel && !gsBtTargeting && bg1->priority == 3;
	}
	gsBtIconBg1Now = gsBtIconBg1;
	if (!gsUiNeedWindow && gsUiLayout) {
		// Not once a message is up: the icon row can still be at priority 0
		// for a frame as the first action's message starts.
		bool commands = gsBtIconBg1 && softwareRenderer->bg[1].priority == 0 && !gsBtMessage;
		gsUiRow = gsBtList || (y < 32 && gsBtHud) || commands ||
		          (y >= 119 && gsBtPanel && (gsUiBattleAll || !gsBtMessage));
		// In between, with a panel up and no message nor targeting: a line
		// with anything of BG0 on it (a Psynergy / item list or its
		// description, also half drawn as it opens or closes), from this
		// line's own VRAM. Tile rows 13-14 (104-119) hold the target's name
		// strip while targeting, with nothing above it: those go down only
		// under a list (BG0 in rows 4-12).
		if (!gsUiRow && !gsBtTargeting && !gsBtMessage && gsBtPanel && y >= 32 && y < 119 &&
		    softwareRenderer->bg[0].enabled && !softwareRenderer->bg[0].size) {
			const struct GBAVideoSoftwareBackground* bg0 = &softwareRenderer->bg[0];
			const uint16_t* map = &softwareRenderer->d.vram[bg0->screenBase >> 1];
			int ty0 = (y + bg0->y) >> 3;
			int ty1 = ty0;
			if (y >= 104) {
				ty0 = (bg0->y >> 3) + 4;
				ty1 = (bg0->y >> 3) + 12;
			}
			int ty, tx;
			for (ty = ty0; ty <= ty1 && !gsUiRow; ++ty) {
				for (tx = 0; tx < 30; ++tx) {
					if (map[(ty & 31) * 32 + ((tx + (bg0->x >> 3)) & 31)] & 0x3FF) {
						gsUiRow = true;
						break;
					}
				}
			}
		}
	}
	// Battle panel lines left on top (a message) still send down their UI
	// sprites (portrait, command icons: never part of a message), so the
	// frame the command menu comes in shows none of it on top.
	// And in the command phase so do the ones in between (the list's hand,
	// left a frame as a list closes while the icon row slides back in at
	// priority 1), except while targeting (BG1 at priority 3), whose cursor
	// stays on top.
	// Not with a message box up (its prompt arrow stays with it on top).
	bool gsUiSprRow = gsUiSplitFrame && !gsUiNeedWindow && !gsUiRow && !gsBtMessage && gsBtPanel &&
	                  (y >= 119 || !gsBtTargeting);
	// The command icon row's lines (y >= 136; BG1 above them is the battle
	// floor): BG1 goes down at any priority, while it's the icon row: in the
	// command phase only (BG1 keeps that setup all battle; a summon draws its
	// body on it, Boreal's down to y 160).
	bool gsUiBg1Row = gsUiSplitFrame && !gsUiNeedWindow && gsUiWithBg1 && gsBtIconBg1 && gsBtPanel && gsLatchCommands &&
	                  y >= 136;
	// The UI's sprites go in a layer of their own first, so the ones under
	// them (people behind a window) still come out whole in the frame.
	GS_RP_ADD(GS_RP_UICHK, gsRpT);
	GS_RP_T(gsRpT);
	// While targeting, the HUD's lines go down without their sprites: a tall
	// enemy's target cursor sits over the HP box (Hydros Statue: y 19), and
	// the HUD itself has none then.
	if (gsUiComposeFrame && (gsUiSprRow || (gsUiRow && !(gsBtTargeting && y < 32)))) {
		int cycles = softwareRenderer->spriteCyclesRemaining;
		gsSpritePrio = 0;
		uiSpriteLayers = GBAVideoSoftwareRendererPreprocessSpriteLayer(softwareRenderer, y);
		gsUiSprX0 = gsSprX0;
		gsUiSprX1 = gsSprX1;
		if (GS_UI_ROW_CACHE || gsUiRowCacheField) {
			// (The rows' keys take in the whole line.)
			memcpy(gsUiSpriteLayer, softwareRenderer->spriteLayer, sizeof(gsUiSpriteLayer));
		} else if (gsSprX1 > gsSprX0) {
			memcpy(&gsUiSpriteLayer[gsSprX0], &softwareRenderer->spriteLayer[gsSprX0],
			       (gsSprX1 - gsSprX0) * sizeof(gsUiSpriteLayer[0]));
		}
		int sx;
		for (sx = gsSprX0; sx < gsSprX1; ++sx) {
			softwareRenderer->spriteLayer[sx] = FLAG_UNWRITTEN;
		}
		softwareRenderer->spriteCyclesRemaining = cycles;
		gsSpritePrio = 1;
	}
	GS_RP_ADD(GS_RP_UISPR, gsRpT);
	bool gsStereoLine = gsStripNow && gsSpriteTexRows && !GS_EXP(0x20);
	gsSemiDetect = gsStereoLine;
	gsSemiSeen = false;
	GS_RP_T(gsRpT);
#endif
	int spriteLayers = GBAVideoSoftwareRendererPreprocessSpriteLayer(softwareRenderer, y);
#ifdef __3DS__
	GS_RP_ADD(GS_RP_SPR, gsRpT);
	gsSpritePrio = -1;
	gsSemiDetect = false;
	// (Not without sprites: both passes would be the same; the plain stereo
	// path below just blanks its row.)
	// Floating effects (gsFx3dMode 2): the alpha-blended effect layers (BG1-3,
	// first targets) float whole with the sprites: the line is composed as
	// the frame shows it and once more without them and the sprites (the
	// flat background), and every pixel that differs goes up with its
	// composed colour.
	int gsFxBgMask = 0;
	if (gsFx3dMode == 2 && gsStereoLine && softwareRenderer->blendEffect == BLEND_ALPHA) {
		int i;
		for (i = 1; i < 4; ++i) {
			const struct GBAVideoSoftwareBackground* fxBg = &softwareRenderer->bg[i];
			if (fxBg->enabled == ENABLED_MAX && fxBg->target1) {
				gsFxBgMask |= 1 << i;
			}
		}
	}
	bool gsMixLine = gsStereoLine && (gsFxBgMask || (spriteLayers && (gsSemiSeen ||
	                                  (!gsSemiPlain && softwareRenderer->target1Obj && softwareRenderer->blendEffect == BLEND_ALPHA))));
	bool gsSemiSplit = gsStereoLine && !gsMixLine;
	bool gsSpritesOnLine = spriteLayers != 0;
	int gsMixPass = 0;
	// The second pass of a mix line only matters where its sprites are (the
	// merge below takes the first pass everywhere else): it composes just
	// their span.
	// The backgrounds draw exactly from start to end, so nothing outside the
	// span changes after the first pass either: only the span is kept,
	// restored and merged.
	int gsMixX0 = 0, gsMixX1 = 0;
	GS_RP_T(gsRpT);
	if (gsMixLine) {
		const uint32_t* layer = softwareRenderer->spriteLayer;
		int sx;
		for (sx = 0; sx < GBA_VIDEO_HORIZONTAL_PIXELS && layer[sx] == FLAG_UNWRITTEN; ++sx) {
		}
		gsMixX0 = sx;
		for (sx = GBA_VIDEO_HORIZONTAL_PIXELS; sx > gsMixX0 && layer[sx - 1] == FLAG_UNWRITTEN; --sx) {
		}
		gsMixX1 = sx;
		if (gsFxBgMask) {
			// The effect spans the whole line.
			gsMixX0 = 0;
			gsMixX1 = GBA_VIDEO_HORIZONTAL_PIXELS;
		}
		if (gsMixX1 > gsMixX0) {
			size_t n = (gsMixX1 - gsMixX0) * sizeof(uint32_t);
			memcpy(&gsStereoPx[gsMixX0], &layer[gsMixX0], n);
			memcpy(&gsMixRow0[gsMixX0], &softwareRenderer->row[gsMixX0], n);
		}
	}
	GS_RP_ADD(GS_RP_MIX, gsRpT);
#endif
#if defined(__3DS__) && defined(GS_PERF_LOG)
	// For the residue detector: priority-0 sprite pixels left in the frame.
	int gsResidueSprPx = 0;
	if (gsUiTraceOn) {
		int sx;
		for (sx = 0; sx < GBA_VIDEO_HORIZONTAL_PIXELS; ++sx) {
			uint32_t px = softwareRenderer->spriteLayer[sx];
			gsResidueSprPx += (px & FLAG_UNWRITTEN) != FLAG_UNWRITTEN && !(px & FLAG_PRIORITY);
		}
	}
#endif

#ifdef __3DS__
	// gsStripNow doubles as "are we currently rendering for the stereo
	// top screen": skip this whole scanline's extra work otherwise (other
	// screen modes don't use the sprite layer at all).
	GS_RP_T(gsRpT);
	{
		if (gsSemiSplit && !spriteLayers) {
			// No sprite on the line: its layer is all unwritten (cleared per
			// line by PreprocessBuffer), so its stereo row is blank.
			if (gsSpriteRowUsed[y]) {
				memset(&gsSpriteTexRows[y * 256], 0, GBA_VIDEO_HORIZONTAL_PIXELS * sizeof(uint16_t));
				gsSpriteRowUsed[y] = false;
			}
		} else if (gsSemiSplit) {
			_gsStereoSpriteRow(softwareRenderer, y);
			// The frame's own layer is empty now.
			gsOccludeLayers = spriteLayers;
			spriteLayers = 0;
		}
	}
	GS_RP_ADD(GS_RP_ST, gsRpT);
#endif

	int w;
	unsigned priority;
#ifdef __3DS__
	bool gsUiSplitNow = gsUiSplitFrame && gsUiRow;
	// The sprite row's columns in gsStereoPx (the sprites' own, or a mix
	// line's), for the name.
	bool gsNameNow = gsStereoLine && !gsUiSplitNow && _gsNameLine(softwareRenderer, y);
	int gsNameX0 = gsMixLine ? gsMixX0 : gsSpritesOnLine ? gsSprX0 : 0;
	int gsNameX1 = gsMixLine ? gsMixX1 : gsSpritesOnLine ? gsSprX1 : 0;
	if (gsNameNow) {
		memset(gsNamePx, 0, sizeof(gsNamePx));
	}
gsCompose:
	GS_RP_T(gsRpT);
#else
	bool gsUiSplitNow = false;
#endif
	int gsWinEnd = 0;
	for (w = 0; w < softwareRenderer->nWindows; ++w) {
		softwareRenderer->start = gsWinEnd;
		softwareRenderer->end = gsWinEnd = softwareRenderer->windows[w].endX;
#ifdef __3DS__
		if (gsMixPass) {
			if (softwareRenderer->start < gsMixX0) {
				softwareRenderer->start = gsMixX0;
			}
			if (softwareRenderer->end > gsMixX1) {
				softwareRenderer->end = gsMixX1;
			}
			if (softwareRenderer->start >= softwareRenderer->end) {
				continue;
			}
		}
#endif
		softwareRenderer->currentWindow = softwareRenderer->windows[w].control;
		GBAVideoSoftwareRendererPrepareWindow(softwareRenderer);
#ifdef __3DS__
		bool gsBgDrawn = false;
#endif
		for (priority = 0; priority < 4; ++priority) {
			if (spriteLayers & (1 << priority)) {
				GBAVideoSoftwareRendererPostprocessSprite(softwareRenderer, priority);
			}
#ifdef __3DS__
			// The stereo layer is drawn over everything, so its sprites come
			// off it where a background in front of them (drawn by now)
			// covers them.
			if (gsBgDrawn && (gsOccludeLayers & (1 << priority))) {
				_gsStereoOcclude(softwareRenderer, y, priority);
			}
			gsBgDrawn = gsBgDrawn || softwareRenderer->bg[0].priority == priority || softwareRenderer->bg[1].priority == priority ||
			            softwareRenderer->bg[2].priority == priority || softwareRenderer->bg[3].priority == priority;
#endif
			// Split: in battle BG0 goes down whole; outside, all of it but the
			// windows stays.
			if (!(gsUiSplitNow && !gsUiNeedWindow) && TEST_LAYER_ENABLED(0) &&
			    GBARegisterDISPCNTGetMode(softwareRenderer->dispcnt) < 2) {
#ifdef __3DS__
				if (gsNameNow) {
					// (Its second pass goes without it.)
					if (!gsMixPass) {
						int n = softwareRenderer->end - softwareRenderer->start;
						memcpy(&gsNameBefore[softwareRenderer->start], &softwareRenderer->row[softwareRenderer->start],
						       n * sizeof(uint32_t));
						GBAVideoSoftwareRendererDrawBackgroundMode0(softwareRenderer, &softwareRenderer->bg[0], y);
						_gsNameTake(softwareRenderer);
					}
				} else
#endif
				{
					gsBg0PalSel = gsUiSplitNow ? 2 : 0;
					GBAVideoSoftwareRendererDrawBackgroundMode0(softwareRenderer, &softwareRenderer->bg[0], y);
					gsBg0PalSel = 0;
				}
			}
			if (!(gsUiSplitNow && gsUiWithBg1 && gsLatchCommands && gsBtIconBg1Now && priority == 0) && !gsUiBg1Row && !(gsMixPass && (gsFxBgMask & 2)) && TEST_LAYER_ENABLED(1) &&
			    GBARegisterDISPCNTGetMode(softwareRenderer->dispcnt) < 2) {
				GBAVideoSoftwareRendererDrawBackgroundMode0(softwareRenderer, &softwareRenderer->bg[1], y);
			}
			if (TEST_LAYER_ENABLED(2) && !(gsMixPass && (gsFxBgMask & 4))) {
				switch (GBARegisterDISPCNTGetMode(softwareRenderer->dispcnt)) {
				case 0:
					GBAVideoSoftwareRendererDrawBackgroundMode0(softwareRenderer, &softwareRenderer->bg[2], y);
					break;
				case 1:
				case 2:
					GBAVideoSoftwareRendererDrawBackgroundMode2(softwareRenderer, &softwareRenderer->bg[2], y);
					break;
				case 3:
					GBAVideoSoftwareRendererDrawBackgroundMode3(softwareRenderer, &softwareRenderer->bg[2], y);
					break;
				case 4:
					GBAVideoSoftwareRendererDrawBackgroundMode4(softwareRenderer, &softwareRenderer->bg[2], y);
					break;
				case 5:
					GBAVideoSoftwareRendererDrawBackgroundMode5(softwareRenderer, &softwareRenderer->bg[2], y);
					break;
				}
			}
			if (TEST_LAYER_ENABLED(3) && !(gsMixPass && (gsFxBgMask & 8))) {
				switch (GBARegisterDISPCNTGetMode(softwareRenderer->dispcnt)) {
				case 0:
					GBAVideoSoftwareRendererDrawBackgroundMode0(softwareRenderer, &softwareRenderer->bg[3], y);
					break;
				case 2:
					GBAVideoSoftwareRendererDrawBackgroundMode2(softwareRenderer, &softwareRenderer->bg[3], y);
					break;
				}
			}
		}
	}

#ifdef __3DS__
	GS_RP_ADD(gsMixPass ? GS_RP_MIX : GS_RP_COMP, gsRpT);
#endif

	// Wide view: extend background-only rendering past the real GBA_VIDEO_HORIZONTAL_PIXELS edge.
	// Sprites/OBJs are intentionally not extended here: the game itself only populates OAM for
	// sprites near the normal screen, so there is nothing meaningful to draw for them out here.
	if (softwareRenderer->wideView && GBARegisterDISPCNTGetMode(softwareRenderer->dispcnt) == 0) {
		int ext;
		for (ext = GBA_VIDEO_HORIZONTAL_PIXELS; ext < GBA_VIDEO_HORIZONTAL_PIXELS + GBA_VIDEO_WIDE_MARGIN; ext += 4) {
			softwareRenderer->row[ext] = FLAG_UNWRITTEN;
			softwareRenderer->row[ext + 1] = FLAG_UNWRITTEN;
			softwareRenderer->row[ext + 2] = FLAG_UNWRITTEN;
			softwareRenderer->row[ext + 3] = FLAG_UNWRITTEN;
		}
		softwareRenderer->start = GBA_VIDEO_HORIZONTAL_PIXELS;
		softwareRenderer->end = GBA_VIDEO_HORIZONTAL_PIXELS + GBA_VIDEO_WIDE_MARGIN;
		for (priority = 0; priority < 4; ++priority) {
			if (!(gsUiSplitNow && !gsUiNeedWindow) && TEST_LAYER_ENABLED(0)) {
				gsBg0PalSel = gsUiSplitNow ? 2 : 0;
				GBAVideoSoftwareRendererDrawBackgroundMode0(softwareRenderer, &softwareRenderer->bg[0], y);
				gsBg0PalSel = 0;
			}
			if (TEST_LAYER_ENABLED(1)) {
				GBAVideoSoftwareRendererDrawBackgroundMode0(softwareRenderer, &softwareRenderer->bg[1], y);
			}
			if (TEST_LAYER_ENABLED(2)) {
				GBAVideoSoftwareRendererDrawBackgroundMode0(softwareRenderer, &softwareRenderer->bg[2], y);
			}
			if (TEST_LAYER_ENABLED(3)) {
				GBAVideoSoftwareRendererDrawBackgroundMode0(softwareRenderer, &softwareRenderer->bg[3], y);
			}
		}
	}

#if defined(__3DS__) && defined(GS_PERF_LOG)
	// Residue detector (battle): UI pixels left on the top screen, i.e. BG0
	// or priority-0 sprite pixels on a line with no message nor targeting.
	// One line per frame that has any, with the decisions behind it, to
	// sdmc:/3ds/mgba/ui_residue.log.
	{
		static uint32_t frameNo = 0;
		// Only with sdmc:/3ds/mgba/uitrace.on (its SD writes stall frames and
		// would spoil timing measurements otherwise).
		static int enabled = -1;
		if (enabled < 0) {
			FILE* on = fopen("sdmc:/3ds/mgba/uitrace.on", "r");
			enabled = on != NULL;
			gsUiTraceOn = enabled;
			if (on) {
				fclose(on);
			}
		}
		static int firstY = -1, lastY = -1, bg0Px = 0, sprPx = 0, logged = 0;
		static char state[160];
		if (y == 0) {
			if (enabled && firstY >= 0 && logged < 300) {
				FILE* f = fopen("sdmc:/3ds/mgba/ui_residue.log", "a");
				if (f) {
					fprintf(f, "f%u lines %d-%d bg0px=%d sprpx=%d | %s\n", frameNo, firstY, lastY, bg0Px, sprPx, state);
					fclose(f);
				}
				++logged;
			}
			++frameNo;
			firstY = lastY = -1;
			bg0Px = sprPx = 0;
		}
		if (gsUiSplitFrame && !gsUiNeedWindow && gsUiLayout && !gsBtTargeting && !gsBtMessage) {
			// BG0 tiles drawn on top on this line (not split), and priority-0
			// sprite pixels left in the frame's sprite layer.
			int b = 0, s = gsResidueSprPx;
			if (!gsUiRow && softwareRenderer->bg[0].enabled && !softwareRenderer->bg[0].size) {
				const struct GBAVideoSoftwareBackground* bg0 = &softwareRenderer->bg[0];
				const uint16_t* map = &softwareRenderer->d.vram[(bg0->screenBase >> 1) + (((y + bg0->y) >> 3) & 31) * 32];
				int tx;
				for (tx = 0; tx < 30; ++tx) {
					b += (map[(tx + (bg0->x >> 3)) & 31] & 0x3FF) != 0;
				}
			}
			if (b || s) {
				if (firstY < 0) {
					firstY = y;
					snprintf(state, sizeof(state), "y%d msg=%d row=%d spr=%d panel=%d list=%d hud=%d bg0y=%d bg1prio=%d icon=%d layout=%d rows15-19=%d,%d,%d,%d,%d",
					         y, gsBtMessage, gsUiRow, gsUiSprRow, gsBtPanel, gsBtList, gsBtHud, softwareRenderer->bg[0].y,
					         softwareRenderer->bg[1].priority, gsBtIconBg1,
					         gsUiLayout, _gsBg0RowTiles(softwareRenderer, 15), _gsBg0RowTiles(softwareRenderer, 16),
					         _gsBg0RowTiles(softwareRenderer, 17), _gsBg0RowTiles(softwareRenderer, 18),
					         _gsBg0RowTiles(softwareRenderer, 19));
				}
				lastY = y;
				bg0Px += b;
				sprPx += s;
			}
		}
	}
#endif
#if defined(__3DS__) && defined(GS_PERF_LOG)
	GS_RP_T(gsRpT);
#endif
#ifdef __3DS__
	if (gsMixPass) {
		gsPostX0 = gsMixX0;
		gsPostX1 = gsMixX1;
	}
#endif
	GBAVideoSoftwareRendererPostprocessBuffer(softwareRenderer);
#ifdef __3DS__
	gsPostX0 = 0;
	gsPostX1 = GBA_VIDEO_HORIZONTAL_PIXELS;
#endif
	{
		// Semi-transparent Golden Sun windows (software-mode0.c).
		extern void gsDialogBlendRow(struct GBAVideoSoftwareRenderer* renderer);
		gsDialogBlendRow(softwareRenderer);
	}
#ifdef __3DS__
	GS_RP_ADD(GS_RP_POST, gsRpT);
	if (gsMixLine) {
		if (gsMixPass == 0) {
			// Composed with the sprites: keep it, then once more without.
			if (gsMixX1 > gsMixX0) {
				size_t n = (gsMixX1 - gsMixX0) * sizeof(uint32_t);
				memcpy(&gsMixA[gsMixX0], &softwareRenderer->row[gsMixX0], n);
				memcpy(&softwareRenderer->row[gsMixX0], &gsMixRow0[gsMixX0], n);
			}
			spriteLayers = 0;
			gsMixPass = 1;
#ifdef GS_PERF_LOG
			++gsRenderMixLines;
#endif
			goto gsCompose;
		}
		GS_RP_T(gsRpT);
		_gsStereoMixRow(softwareRenderer, y, gsMixX0, gsMixX1, gsFxBgMask != 0);
		GS_RP_ADD(GS_RP_ST, gsRpT);
	}
	if (gsNameNow) {
		_gsNameRow(softwareRenderer, y, gsNameX0, gsNameX1);
	}
#endif

#if defined(__3DS__) && defined(GS_PERF_LOG)
	GS_RP_T(gsRpT);
#endif
	if (GBARegisterDISPCNTGetMode(softwareRenderer->dispcnt) != 0) {
		if (softwareRenderer->bg[2].enabled == ENABLED_MAX) {
			softwareRenderer->bg[2].sx += softwareRenderer->bg[2].dmx;
			softwareRenderer->bg[2].sy += softwareRenderer->bg[2].dmy;
		}
		if (softwareRenderer->bg[3].enabled == ENABLED_MAX) {
			softwareRenderer->bg[3].sx += softwareRenderer->bg[3].dmx;
			softwareRenderer->bg[3].sy += softwareRenderer->bg[3].dmy;
		}
	}

	if (softwareRenderer->bg[0].enabled != 0 && softwareRenderer->bg[0].enabled < ENABLED_MAX) {
		++softwareRenderer->bg[0].enabled;
		DIRTY_SCANLINE(softwareRenderer, y);
	}
	if (softwareRenderer->bg[1].enabled != 0 && softwareRenderer->bg[1].enabled < ENABLED_MAX) {
		++softwareRenderer->bg[1].enabled;
		DIRTY_SCANLINE(softwareRenderer, y);
	}
	if (softwareRenderer->bg[2].enabled != 0 && softwareRenderer->bg[2].enabled < ENABLED_MAX) {
		++softwareRenderer->bg[2].enabled;
		DIRTY_SCANLINE(softwareRenderer, y);
	}
	if (softwareRenderer->bg[3].enabled != 0 && softwareRenderer->bg[3].enabled < ENABLED_MAX) {
		++softwareRenderer->bg[3].enabled;
		DIRTY_SCANLINE(softwareRenderer, y);
	}

	int x;
	if (softwareRenderer->stereo) {
		for (x = 0; x < GBA_VIDEO_HORIZONTAL_PIXELS; x += 4) {
			row[x] = softwareRenderer->row[x] & (M_COLOR_RED | M_COLOR_BLUE);
			row[x] |= softwareRenderer->row[x + 1] & M_COLOR_GREEN;
			row[x + 1] = softwareRenderer->row[x + 1] & (M_COLOR_RED | M_COLOR_BLUE);
			row[x + 1] |= softwareRenderer->row[x] & M_COLOR_GREEN;
			row[x + 2] = softwareRenderer->row[x + 2] & (M_COLOR_RED | M_COLOR_BLUE);
			row[x + 2] |= softwareRenderer->row[x + 3] & M_COLOR_GREEN;
			row[x + 3] = softwareRenderer->row[x + 3] & (M_COLOR_RED | M_COLOR_BLUE);
			row[x + 3] |= softwareRenderer->row[x + 2] & M_COLOR_GREEN;

		}
	} else {
#ifdef COLOR_16_BIT
		for (x = 0; x < GBA_VIDEO_HORIZONTAL_PIXELS; x += 4) {
			row[x] = softwareRenderer->row[x];
			row[x + 1] = softwareRenderer->row[x + 1];
			row[x + 2] = softwareRenderer->row[x + 2];
			row[x + 3] = softwareRenderer->row[x + 3];
		}
#else
		memcpy(row, softwareRenderer->row, GBA_VIDEO_HORIZONTAL_PIXELS * sizeof(*row));
#endif
		if (softwareRenderer->wideView) {
			for (x = GBA_VIDEO_HORIZONTAL_PIXELS; x < GBA_VIDEO_HORIZONTAL_PIXELS + GBA_VIDEO_WIDE_MARGIN; ++x) {
				row[x] = softwareRenderer->row[x];
			}
		}
	}
#ifdef __3DS__
	GS_RP_ADD(GS_RP_OUT, gsRpT);
	GS_RP_T(gsRpT);
	if ((gsUiSplitNow || gsUiSprRow) && gsUiComposeFrame) {
		_gsUiComposeRow(softwareRenderer, y, uiSpriteLayers, gsUiSplitNow, gsUiBg1Row);
	} else if (gsUiTexRows && gsUiRowUsed[y]) {
		memset(&gsUiTexRows[y * 256], 0, GBA_VIDEO_HORIZONTAL_PIXELS * sizeof(uint16_t));
		gsUiRowUsed[y] = false;
		_gsUiRowForget(y);
		gsUiDirty = true;
	}
	GS_RP_ADD(GS_RP_UI, gsRpT);
#else
	UNUSED(uiSpriteLayers);
#endif
#if defined(__3DS__) && defined(GS_DIAGNOSTICS)
	{
		u64 _rt1 = svcGetSystemTick();
		gsRenderAccumMs += (float) ((_rt1 - _rt0) / CPU_TICKS_PER_MSEC);
	}
#endif
}

#ifdef __3DS__
// Battle letterbox off (gsBattleFullBg): under the letterbox the game also
// changes BG2CNT per line (HBlank DMA), to an empty layer below window 0,
// since nothing shows there. Those lines take BG2CNT as it was on the
// window's last line instead, so the battle background goes on down.
struct GsBgCnt {
	unsigned priority;
	uint32_t charBase;
	int mosaic;
	int multipalette;
	uint32_t screenBase;
	int overflow;
	int size;
};

static void _gsBgCntGet(const struct GBAVideoSoftwareBackground* bg, struct GsBgCnt* c) {
	c->priority = bg->priority;
	c->charBase = bg->charBase;
	c->mosaic = bg->mosaic;
	c->multipalette = bg->multipalette;
	c->screenBase = bg->screenBase;
	c->overflow = bg->overflow;
	c->size = bg->size;
}

static void _gsBgCntSet(struct GBAVideoSoftwareRenderer* renderer, struct GBAVideoSoftwareBackground* bg,
                        const struct GsBgCnt* c) {
	bg->priority = c->priority;
	bg->charBase = c->charBase;
	bg->mosaic = c->mosaic;
	bg->multipalette = c->multipalette;
	bg->screenBase = c->screenBase;
	bg->overflow = c->overflow;
	bg->size = c->size;
	bg->yCache = -1;
	_updateFlags(renderer, bg);
}
#endif

static void GBAVideoSoftwareRendererDrawScanline(struct GBAVideoRenderer* renderer, int y) {
#ifdef __3DS__
	struct GBAVideoSoftwareRenderer* softwareRenderer = (struct GBAVideoSoftwareRenderer*) renderer;
	const struct WindowN* win0 = &softwareRenderer->winN[0];
	if (gsBattleFullBg && gsUiLayout && GBARegisterDISPCNTIsWin0Enable(softwareRenderer->dispcnt) && !win0->h.start &&
	    win0->h.end >= GBA_VIDEO_HORIZONTAL_PIXELS && win0->v.end > win0->v.start && win0->v.end <= GBA_VIDEO_VERTICAL_PIXELS) {
		// Only below the window: above it (lines 0-15) the battle background
		// has nothing (the window's first line's BG2CNT there shows a stripe
		// of repeated wall tiles), so those lines keep the game's own.
		static struct GsBgCnt last;
		static bool lastValid;
		struct GBAVideoSoftwareBackground* bg2 = &softwareRenderer->bg[2];
		if (y == win0->v.end - 1) {
			_gsBgCntGet(bg2, &last);
			lastValid = true;
		} else if (y >= win0->v.end && lastValid) {
			struct GsBgCnt own;
			_gsBgCntGet(bg2, &own);
			_gsBgCntSet(softwareRenderer, bg2, &last);
			DIRTY_SCANLINE(softwareRenderer, y);
			_drawScanline(renderer, y);
			_gsBgCntSet(softwareRenderer, bg2, &own);
			return;
		}
	}
#endif
	_drawScanline(renderer, y);
}

static void GBAVideoSoftwareRendererFinishFrame(struct GBAVideoRenderer* renderer) {
	struct GBAVideoSoftwareRenderer* softwareRenderer = (struct GBAVideoSoftwareRenderer*) renderer;

#ifdef GS_PERF_LOG
	// exp.on bit 2: a running hash of every frame drawn (A/B of the picture).
	extern uint32_t gsExpFlags;
	// (The first frames after the reset at the state load are left out: the
	// render thread may still be finishing one from before it.)
	if ((gsExpFlags & 4) && softwareRenderer->outputBuffer && ++gsFbFrames > 4) {
		uint32_t h = gsFbHash;
		unsigned overPx = 0;
		int y, x;
		for (y = 0; y < GBA_VIDEO_VERTICAL_PIXELS; ++y) {
			const mColor* row = &softwareRenderer->outputBuffer[softwareRenderer->outputBufferStride * y];
			// As seen: the stereo sprite layer over the frame.
			const uint16_t* over = gsStripNow && gsSpriteTexRows && !GS_EXP(0x20) ? &gsSpriteTexRows[256 * y] : NULL;
			for (x = 0; x < GBA_VIDEO_HORIZONTAL_PIXELS; ++x) {
				uint16_t v = over ? over[x] : 0;
				overPx += v != 0;
				h = (h ^ (v ? (v & 0xFFC0) | ((v >> 1) & 0x1F) : row[x] & 0xFFDF)) * 16777619u;
			}
			if (gsUiTexRows) {
				for (x = 0; x < GBA_VIDEO_HORIZONTAL_PIXELS; ++x) {
					h = (h ^ gsUiTexRows[256 * y + x]) * 16777619u;
				}
			}
		}
		gsFbHash = h;
		// Each frame's own hash, pixels in the stereo layer and lines composed
		// twice, 256 at a time: fbhash.log.
		static uint32_t frames[256];
		static uint16_t overs[256], mixes[256];
		overs[gsFbFrames & 255] = overPx;
		mixes[gsFbFrames & 255] = gsRenderMixLines;
		static uint32_t before;
		frames[gsFbFrames & 255] = h ^ before;
		before = h;
		if ((gsFbFrames & 255) == 255) {
			FILE* f = fopen("sdmc:/3ds/mgba/fbhash.log", "a");
			if (f) {
				for (x = 0; x < 256; ++x) {
					fprintf(f, "%u %08X %u %u\n", (gsFbFrames & ~255) + x, (unsigned) frames[x], overs[x], mixes[x]);
				}
				fclose(f);
			}
		}
	}
#endif
#ifdef __3DS__
	_gsPublishFrame(softwareRenderer);
#endif
	softwareRenderer->nextY = 0;
	if (softwareRenderer->temporaryBuffer) {
		mappedMemoryFree(softwareRenderer->temporaryBuffer, GBA_VIDEO_HORIZONTAL_PIXELS * GBA_VIDEO_VERTICAL_PIXELS * 4);
		softwareRenderer->temporaryBuffer = 0;
	}
	softwareRenderer->bg[2].sx = softwareRenderer->bg[2].refx;
	softwareRenderer->bg[2].sy = softwareRenderer->bg[2].refy;
	softwareRenderer->bg[3].sx = softwareRenderer->bg[3].refx;
	softwareRenderer->bg[3].sy = softwareRenderer->bg[3].refy;

	if (softwareRenderer->bg[0].enabled > 0) {
		softwareRenderer->bg[0].enabled = ENABLED_MAX;
	}
	if (softwareRenderer->bg[1].enabled > 0) {
		softwareRenderer->bg[1].enabled = ENABLED_MAX;
	}
	if (softwareRenderer->bg[2].enabled > 0) {
		softwareRenderer->bg[2].enabled = ENABLED_MAX;
	}
	if (softwareRenderer->bg[3].enabled > 0) {
		softwareRenderer->bg[3].enabled = ENABLED_MAX;
	}

	int i;
	for (i = 0; i < 2; ++i) {
		struct WindowN* win = &softwareRenderer->winN[i];
		if (win->v.end >= GBA_VIDEO_VERTICAL_PIXELS && win->v.end < VIDEO_VERTICAL_TOTAL_PIXELS) {
			win->on = false;
		}

		if (win->v.start >= GBA_VIDEO_VERTICAL_PIXELS &&
		    win->v.start < VIDEO_VERTICAL_TOTAL_PIXELS &&
		    win->v.start > win->v.end) {
			win->on = true;
		}
	}
}

static void GBAVideoSoftwareRendererGetPixels(struct GBAVideoRenderer* renderer, size_t* stride, const void** pixels) {
	struct GBAVideoSoftwareRenderer* softwareRenderer = (struct GBAVideoSoftwareRenderer*) renderer;
	*stride = softwareRenderer->outputBufferStride;
	*pixels = softwareRenderer->outputBuffer;
}

static void GBAVideoSoftwareRendererPutPixels(struct GBAVideoRenderer* renderer, size_t stride, const void* pixels) {
	struct GBAVideoSoftwareRenderer* softwareRenderer = (struct GBAVideoSoftwareRenderer*) renderer;

	const mColor* colorPixels = pixels;
	unsigned i;
	for (i = 0; i < GBA_VIDEO_VERTICAL_PIXELS; ++i) {
		memmove(&softwareRenderer->outputBuffer[softwareRenderer->outputBufferStride * i], &colorPixels[stride * i], GBA_VIDEO_HORIZONTAL_PIXELS * BYTES_PER_PIXEL);
	}
}

static void _enableBg(struct GBAVideoSoftwareRenderer* renderer, int bg, bool active) {
	int wasActive = renderer->bg[bg].enabled;
	if (!active) {
		if (renderer->nextY == 0 || (wasActive > 0 && wasActive < ENABLED_MAX)) {
			renderer->bg[bg].enabled = 0;
		} else if (wasActive == ENABLED_MAX) {
			renderer->bg[bg].enabled = -2;
		}
	} else if (!wasActive && active) {
		if (renderer->nextY == 0) {
			// TODO: Investigate in more depth how switching background works in different modes
			renderer->bg[bg].enabled = ENABLED_MAX;
		} else if (GBARegisterDISPCNTGetMode(renderer->dispcnt) > 2) {
			renderer->bg[bg].enabled = 2;
		} else {
			renderer->bg[bg].enabled = 1;
		}
	} else if (wasActive < 0 && active) {
		renderer->bg[bg].enabled = ENABLED_MAX;
	}
}

static void GBAVideoSoftwareRendererUpdateDISPCNT(struct GBAVideoSoftwareRenderer* renderer) {
	_enableBg(renderer, 0, GBARegisterDISPCNTGetBg0Enable(renderer->dispcnt));
	_enableBg(renderer, 1, GBARegisterDISPCNTGetBg1Enable(renderer->dispcnt));
	_enableBg(renderer, 2, GBARegisterDISPCNTGetBg2Enable(renderer->dispcnt));
	_enableBg(renderer, 3, GBARegisterDISPCNTGetBg3Enable(renderer->dispcnt));
}

static void GBAVideoSoftwareRendererWriteBGCNT(struct GBAVideoSoftwareRenderer* renderer, struct GBAVideoSoftwareBackground* bg, uint16_t value) {
	UNUSED(renderer);
	bg->priority = GBARegisterBGCNTGetPriority(value);
	bg->charBase = GBARegisterBGCNTGetCharBase(value) << 14;
	bg->mosaic = GBARegisterBGCNTGetMosaic(value);
	bg->multipalette = GBARegisterBGCNTGet256Color(value);
	bg->screenBase = GBARegisterBGCNTGetScreenBase(value) << 11;
	bg->overflow = GBARegisterBGCNTGetOverflow(value);
	bg->size = GBARegisterBGCNTGetSize(value);
	bg->yCache = -1;

	_updateFlags(renderer, bg);
}

static void GBAVideoSoftwareRendererWriteBGX_LO(struct GBAVideoSoftwareBackground* bg, uint16_t value) {
	bg->refx = (bg->refx & 0xFFFF0000) | value;
	bg->sx = bg->refx;
}

static void GBAVideoSoftwareRendererWriteBGX_HI(struct GBAVideoSoftwareBackground* bg, uint16_t value) {
	bg->refx = (bg->refx & 0x0000FFFF) | (value << 16);
	bg->refx <<= 4;
	bg->refx >>= 4;
	bg->sx = bg->refx;
}

static void GBAVideoSoftwareRendererWriteBGY_LO(struct GBAVideoSoftwareBackground* bg, uint16_t value) {
	bg->refy = (bg->refy & 0xFFFF0000) | value;
	bg->sy = bg->refy;
}

static void GBAVideoSoftwareRendererWriteBGY_HI(struct GBAVideoSoftwareBackground* bg, uint16_t value) {
	bg->refy = (bg->refy & 0x0000FFFF) | (value << 16);
	bg->refy <<= 4;
	bg->refy >>= 4;
	bg->sy = bg->refy;
}

static void GBAVideoSoftwareRendererWriteBLDCNT(struct GBAVideoSoftwareRenderer* renderer, uint16_t value) {
	enum GBAVideoBlendEffect oldEffect = renderer->blendEffect;

	renderer->bg[0].target1 = GBARegisterBLDCNTGetTarget1Bg0(value);
	renderer->bg[1].target1 = GBARegisterBLDCNTGetTarget1Bg1(value);
	renderer->bg[2].target1 = GBARegisterBLDCNTGetTarget1Bg2(value);
	renderer->bg[3].target1 = GBARegisterBLDCNTGetTarget1Bg3(value);
	renderer->bg[0].target2 = GBARegisterBLDCNTGetTarget2Bg0(value);
	renderer->bg[1].target2 = GBARegisterBLDCNTGetTarget2Bg1(value);
	renderer->bg[2].target2 = GBARegisterBLDCNTGetTarget2Bg2(value);
	renderer->bg[3].target2 = GBARegisterBLDCNTGetTarget2Bg3(value);

	renderer->blendEffect = GBARegisterBLDCNTGetEffect(value);
	renderer->target1Obj = GBARegisterBLDCNTGetTarget1Obj(value);
	renderer->target1Bd = GBARegisterBLDCNTGetTarget1Bd(value);
	renderer->target2Obj = GBARegisterBLDCNTGetTarget2Obj(value);
	renderer->target2Bd = GBARegisterBLDCNTGetTarget2Bd(value);

	if (oldEffect != renderer->blendEffect) {
		renderer->blendDirty = true;
	}
}

void GBAVideoSoftwareRendererStepWindow(struct GBAVideoSoftwareRenderer* softwareRenderer, int y) {
	int i;
	for (i = 0; i < 2; ++i) {
		struct WindowN* win = &softwareRenderer->winN[i];
		if (y == win->v.start + win->offsetY) {
			win->on = true;
		}
		if (y == win->v.end + win->offsetY) {
			win->on = false;
		}
	}
}

void GBAVideoSoftwareRendererPreprocessBuffer(struct GBAVideoSoftwareRenderer* softwareRenderer) {
	int x;
	for (x = 0; x < GBA_VIDEO_HORIZONTAL_PIXELS; x += 4) {
		softwareRenderer->spriteLayer[x] = FLAG_UNWRITTEN;
		softwareRenderer->spriteLayer[x + 1] = FLAG_UNWRITTEN;
		softwareRenderer->spriteLayer[x + 2] = FLAG_UNWRITTEN;
		softwareRenderer->spriteLayer[x + 3] = FLAG_UNWRITTEN;
	}

	softwareRenderer->windows[0].endX = GBA_VIDEO_HORIZONTAL_PIXELS;
	softwareRenderer->nWindows = 1;
	if (GBARegisterDISPCNTIsWin0Enable(softwareRenderer->dispcnt) || GBARegisterDISPCNTIsWin1Enable(softwareRenderer->dispcnt) || GBARegisterDISPCNTIsObjwinEnable(softwareRenderer->dispcnt)) {
		softwareRenderer->windows[0].control = softwareRenderer->winout;
		if (GBARegisterDISPCNTIsWin1Enable(softwareRenderer->dispcnt) && !softwareRenderer->d.disableWIN[1] && softwareRenderer->winN[1].on) {
			_breakWindow(softwareRenderer, &softwareRenderer->winN[1]);
		}
		bool win0On = softwareRenderer->winN[0].on;
#ifdef __3DS__
		if (gsBattleFullBg && gsUiLayout && !win0On && !softwareRenderer->winN[0].h.start &&
		    softwareRenderer->winN[0].h.end >= GBA_VIDEO_HORIZONTAL_PIXELS) {
			win0On = true;
		}
#endif
		if (GBARegisterDISPCNTIsWin0Enable(softwareRenderer->dispcnt) && !softwareRenderer->d.disableWIN[0] && win0On) {
			_breakWindow(softwareRenderer, &softwareRenderer->winN[0]);
		}
	} else {
		softwareRenderer->windows[0].control.packed = 0xFF;
	}

	GBAVideoSoftwareRendererUpdateDISPCNT(softwareRenderer);

	if (softwareRenderer->lastHighlightAmount != softwareRenderer->d.highlightAmount) {
		softwareRenderer->lastHighlightAmount = softwareRenderer->d.highlightAmount;
		if (softwareRenderer->lastHighlightAmount) {
			softwareRenderer->blendDirty = true;
		}
	}

	if (softwareRenderer->blendDirty) {
		_updatePalettes(softwareRenderer);
		softwareRenderer->blendDirty = false;
	}
	softwareRenderer->forceTarget1 = false;

	int w;
	x = 0;
	for (w = 0; w < softwareRenderer->nWindows; ++w) {
		// TOOD: handle objwin on backdrop
		uint32_t backdrop = FLAG_UNWRITTEN | FLAG_PRIORITY | FLAG_IS_BACKGROUND;
		if (!softwareRenderer->target1Bd || softwareRenderer->blendEffect == BLEND_NONE || softwareRenderer->blendEffect == BLEND_ALPHA || !GBAWindowControlIsBlendEnable(softwareRenderer->windows[w].control.packed)) {
			backdrop |= softwareRenderer->normalPalette[0];
		} else {
			backdrop |= softwareRenderer->variantPalette[0];
		}
		int end = softwareRenderer->windows[w].endX;
		for (; x & 3; ++x) {
			softwareRenderer->row[x] = backdrop;
		}
		for (; x < end - 3; x += 4) {
			softwareRenderer->row[x] = backdrop;
			softwareRenderer->row[x + 1] = backdrop;
			softwareRenderer->row[x + 2] = backdrop;
			softwareRenderer->row[x + 3] = backdrop;
		}
		for (; x < end; ++x) {
			softwareRenderer->row[x] = backdrop;
		}
	}

	softwareRenderer->bg[0].highlight = softwareRenderer->d.highlightBG[0];
	softwareRenderer->bg[1].highlight = softwareRenderer->d.highlightBG[1];
	softwareRenderer->bg[2].highlight = softwareRenderer->d.highlightBG[2];
	softwareRenderer->bg[3].highlight = softwareRenderer->d.highlightBG[3];
}

#ifdef __3DS__
// Clips a window's columns to gsPostX0-gsPostX1.
#define GS_POST_SPAN(X, END) \
	if ((X) < gsPostX0) { \
		(X) = gsPostX0; \
	} \
	if ((END) > gsPostX1) { \
		(END) = gsPostX1; \
	}
#else
#define GS_POST_SPAN(X, END)
#endif

void GBAVideoSoftwareRendererPostprocessBuffer(struct GBAVideoSoftwareRenderer* softwareRenderer) {
	int x, w;
	if (_gsAnyTarget1(softwareRenderer) && softwareRenderer->target2Bd) {
		x = 0;
		for (w = 0; w < softwareRenderer->nWindows; ++w) {
			uint32_t backdrop = 0;
			if (!softwareRenderer->target1Bd || softwareRenderer->blendEffect == BLEND_NONE || softwareRenderer->blendEffect == BLEND_ALPHA || !GBAWindowControlIsBlendEnable(softwareRenderer->windows[w].control.packed)) {
				backdrop |= softwareRenderer->normalPalette[0];
			} else {
				backdrop |= softwareRenderer->variantPalette[0];
			}
			int end = softwareRenderer->windows[w].endX;
			GS_POST_SPAN(x, end);
			for (; x < end; ++x) {
				uint32_t color = softwareRenderer->row[x];
				if (color & FLAG_TARGET_1) {
					softwareRenderer->row[x] = mColorMix5Bit(softwareRenderer->bldb, backdrop, softwareRenderer->blda, color);
				}
			}
		}
	}
	if (softwareRenderer->forceTarget1 && (softwareRenderer->blendEffect == BLEND_DARKEN || softwareRenderer->blendEffect == BLEND_BRIGHTEN)) {
		x = 0;
		for (w = 0; w < softwareRenderer->nWindows; ++w) {
			int end = softwareRenderer->windows[w].endX;
			uint32_t mask = FLAG_REBLEND | FLAG_IS_BACKGROUND;
			uint32_t match = FLAG_REBLEND;
			bool objBlend = GBAWindowControlIsBlendEnable(softwareRenderer->objwin.packed);
			bool winBlend = GBAWindowControlIsBlendEnable(softwareRenderer->windows[w].control.packed);
			if (GBARegisterDISPCNTIsObjwinEnable(softwareRenderer->dispcnt) && objBlend != winBlend) {
				mask |= FLAG_OBJWIN;
				if (objBlend) {
					match |= FLAG_OBJWIN;
				}
			} else if (!winBlend) {
				x = end;
				continue;
			}
			GS_POST_SPAN(x, end);
			if (softwareRenderer->blendEffect == BLEND_DARKEN) {
				for (; x < end; ++x) {
					uint32_t color = softwareRenderer->row[x];
					if ((color & mask) == match) {
						softwareRenderer->row[x] = _darken(color, softwareRenderer->bldy);
					}
				}
			} else if (softwareRenderer->blendEffect == BLEND_BRIGHTEN) {
				for (; x < end; ++x) {
					uint32_t color = softwareRenderer->row[x];
					if ((color & mask) == match) {
						softwareRenderer->row[x] = _brighten(color, softwareRenderer->bldy);
					}
				}
			}
		}
	}
}

int GBAVideoSoftwareRendererPreprocessSpriteLayer(struct GBAVideoSoftwareRenderer* renderer, int y) {
	int w;
	int spriteLayers = 0;
	gsSprX0 = GBA_VIDEO_HORIZONTAL_PIXELS;
	gsSprX1 = 0;
	if (GBARegisterDISPCNTIsObjEnable(renderer->dispcnt) && !renderer->d.disableOBJ) {
		if (renderer->oamDirty) {
			renderer->oamMax = GBAVideoRendererCleanOAM(renderer->d.oam->obj, renderer->sprites, renderer->objOffsetY);
			renderer->oamDirty = false;
		}
		int mosaicV = GBAMosaicControlGetObjV(renderer->mosaic) + 1;
		int mosaicY = y - (y % mosaicV);
		int lastIndex = 0;
		int i;
		for (i = 0; i < renderer->oamMax; ++i) {
			struct GBAVideoRendererSprite* sprite = &renderer->sprites[i];
			int localY = y;
			renderer->end = 0;
			renderer->spriteCyclesRemaining -= 2 * (sprite->index - lastIndex);
			lastIndex = sprite->index;
			if (renderer->spriteCyclesRemaining <= 0) {
				break;
			}
			if (y < sprite->y || y >= sprite->endY) {
				continue;
			}
#ifdef __3DS__
			if (gsSpritePrio >= 0 && gsUiObjIsUi[sprite->index & 127] != (gsSpritePrio == 0)) {
				continue;
			}
			if (gsSemiDetect && !gsSemiPlain && GBAObjAttributesAGetMode(sprite->obj.a) == OBJ_MODE_SEMITRANSPARENT) {
				gsSemiSeen = true;
			}
#endif
			if (GBAObjAttributesAIsMosaic(sprite->obj.a) && mosaicV > 1) {
				localY = mosaicY;
				if (localY < sprite->y && sprite->y < GBA_VIDEO_VERTICAL_PIXELS) {
					localY = sprite->y;
				}
				if (localY >= (sprite->endY & 0xFF)) {
					localY = sprite->endY - 1;
				}
			}
			for (w = 0; w < renderer->nWindows; ++w) {
				renderer->currentWindow = renderer->windows[w].control;
				renderer->start = renderer->end;
				renderer->end = renderer->windows[w].endX;
				// TODO: partial sprite drawing
				if (!GBAWindowControlIsObjEnable(renderer->currentWindow.packed) && !GBARegisterDISPCNTIsObjwinEnable(renderer->dispcnt)) {
					continue;
				}

				int drawn = GBAVideoSoftwareRendererPreprocessSprite(renderer, &sprite->obj, sprite->index, localY);
				spriteLayers |= drawn << GBAObjAttributesCGetPriority(sprite->obj.c);
			}
			renderer->spriteCyclesRemaining -= sprite->cycles;
		}
	}
	if (GS_EXP(0x10)) {
		gsSprX0 = 0;
		gsSprX1 = GBA_VIDEO_HORIZONTAL_PIXELS;
	}
	return spriteLayers;
}

static void _updatePalettes(struct GBAVideoSoftwareRenderer* renderer) {
	int i;
	if (renderer->blendEffect == BLEND_BRIGHTEN) {
		for (i = 0; i < 512; ++i) {
			renderer->variantPalette[i] = _brighten(renderer->normalPalette[i], renderer->bldy);
		}
	} else if (renderer->blendEffect == BLEND_DARKEN) {
		for (i = 0; i < 512; ++i) {
			renderer->variantPalette[i] = _darken(renderer->normalPalette[i], renderer->bldy);
		}
	} else {
		for (i = 0; i < 512; ++i) {
			renderer->variantPalette[i] = renderer->normalPalette[i];
		}
	}
	unsigned highlightAmount = renderer->d.highlightAmount >> 4;

	if (highlightAmount) {
		for (i = 0; i < 512; ++i) {
			renderer->highlightPalette[i] = mColorMix5Bit(0x10 - highlightAmount, renderer->normalPalette[i], highlightAmount, renderer->d.highlightColor);
			renderer->highlightVariantPalette[i] = mColorMix5Bit(0x10 - highlightAmount, renderer->variantPalette[i], highlightAmount, renderer->d.highlightColor);
		}
	}
}

void _updateFlags(struct GBAVideoSoftwareRenderer* renderer, struct GBAVideoSoftwareBackground* background) {
	uint32_t flags = (background->priority << OFFSET_PRIORITY) | (background->index << OFFSET_INDEX) | FLAG_IS_BACKGROUND;
	// (Only matters with a first target somewhere on the line; drawing is
	// quicker without.)
	if (background->target2 && _gsAnyTarget1(renderer)) {
		flags |= FLAG_TARGET_2;
	}
	uint32_t objwinFlags = flags;
	if (renderer->blendEffect == BLEND_ALPHA) {
		if (renderer->blda == 0x10 && renderer->bldb == 0) {
			flags &= ~FLAG_TARGET_2;
			objwinFlags &= ~FLAG_TARGET_2;
		} else if (background->target1) {
			if (GBAWindowControlIsBlendEnable(renderer->currentWindow.packed)) {
				flags |= FLAG_TARGET_1;
			}
			if (GBAWindowControlIsBlendEnable(renderer->objwin.packed)) {
				objwinFlags |= FLAG_TARGET_1;
			}
		}
	}
	background->flags = flags;
	background->objwinFlags = objwinFlags;
	background->variant = background->target1 && GBAWindowControlIsBlendEnable(renderer->currentWindow.packed) && (renderer->blendEffect == BLEND_BRIGHTEN || renderer->blendEffect == BLEND_DARKEN);
}
