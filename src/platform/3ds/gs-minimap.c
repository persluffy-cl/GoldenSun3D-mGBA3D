/* Golden Sun (Spain, AGSS) bottom-screen minimap.
 *
 * Local areas (towns, caves, ...; video mode 0) keep their whole map in
 * EWRAM, found by RAM diffing (see STATUS.md, 2026-10-25):
 *   0x02000408  u16 map ID
 *   0x02010000  128x128 grid, 4 bytes per cell, u16 16x16-block index (12 bits)
 *   0x02020000  block table, 8 bytes per block: TL, TR, BL, BR screen entries
 *   0x02030DB0  camera X/Y (16.16); 0x02030DC0/DC4 area size in px (16.16)
 *   0x02030DD0  one struct per BG layer every 0x30: X/Y (16.16) = camera +
 *               that layer's origin in the grid (ground, then two more)
 *   0x02030EC0  actors, 0x70 bytes each (slot 0 is the player): X at +4,
 *               map Y at +0xC (16.16), sprite pointer at +0x4C
 * When the area changes (and has stayed put for a few frames, so its tiles
 * are in VRAM) the area is split into rooms: groups of 16x16 blocks with
 * something visible, separated by black (interiors pack several houses into
 * one area). The player's room is then composited into a texture -- layers
 * in GBA priority order, minus the alpha-blended light glows -- a few rows
 * per frame, and redone when the player walks into another room. Each frame
 * just draws that texture, the actors' sprites and the player.
 *
 * Tapping the bottom screen toggles a zoomed view that follows the player. */
#include <3ds.h>
#include <citro3d.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include <mgba/core/core.h>
#include <mgba/internal/gba/gba.h>
#include <mgba/internal/gba/renderers/video-software.h>

#include "ctr-gpu.h"
#include "../../gba/gs_rom.h"
#include "gs-title.h"
#include "gs-mark3d.h"

#define MM_STABLE_FRAMES 20
#define MM_REFRESH_FRAMES 90
// Rooms are found on the grid of 16x16 blocks (2048 px / 16).
#define MM_BLOCKS 128
#define MM_UNLABELED 255
// Map pixels composited per frame while a picture is being made.
#define MM_SAMPLES_PER_FRAME 1024
// In the zoomed view one screen pixel shows this many map pixels.
#define MM_ZOOM_DENSITY 1.5f

struct MMLayer {
	int bg;
	// Grid position = area position + (ox, oy) for layers that scroll with
	// the camera; parallax ones (rx, ry: 16.16 rate, below 1.0) go from
	// their camera (lx, ly) instead.
	int ox, oy;
	int lx, ly;
	int32_t rx, ry;
	uint32_t charBase;
	bool bpp8;
	// Last 8x8 tile looked up, as (ty << 8 | tx), and its screen entry.
	int tile;
	uint16_t entry;
};

// The map texture: 512x512 if memory allows (big areas stay sharp when
// zoomed), else 256x256. Content fits in mmMax texels; the 4x4 corner past
// it is solid white, sampled (and tinted) to draw the fallback dot.
static C3D_Tex mmTex;
static uint16_t* mmBuf = NULL;
static int mmTexSize, mmMax;
static bool mmOk = false;
static bool mmIsGoldenSun = false;
// La Edad Perdida (AGFS): the same engine, its field data mostly where
// Golden Sun's is, moved (STATUS.md, 2026-11-11). Only the local areas'
// minimap so far: no world map, logo or title picture.
static bool mmIsGs2 = false;
// Golden Sun Reloaded 2: its own world map and logo files.
static bool mmIsGs2Reloaded = false;
// EWRAM offsets of the game's field data (Golden Sun's by default; the header
// comment has their meaning).
static uint32_t mmAMap = 0x408, mmACam = 0x30DB0, mmALayers = 0x30DD0, mmALayerStep = 0x30;
static uint32_t mmAActors = 0x30EC0, mmAActorStep = 0x70, mmABgPal = 0x33DB8, mmAObjPal = 0x33F78;
static uint32_t mmAMenu = 0x30172; // 0: not known
// The actors' sprites in IWRAM (GS2: 0x03001300).
static uint32_t mmAObjs = 0x03002000;
static bool mmReady = false;
static bool mmLabelsOk = false;
static bool mmZoom = false;
static uint32_t mmSig = 0;
static int mmStable = 0;
static int mmW, mmH;
// The camera's bounds for the part of the area the player is in (0x02030DB8
// / DBC = left / top, DC0 / DC4 = right / bottom, 16.16): the area is often
// bigger (filler blocks the camera never shows, other rooms of a
// multi-room map), and the picture never goes past them.
static int mmBoundX0, mmBoundY0, mmBoundX1, mmBoundY1;

static const uint8_t* mmEw;
static const uint8_t* mmVram;
// The BG palette as it was when the picture was started: the game changes
// it on the fly (fades, lightning), which must not show up halfway down.
static uint16_t mmPal[256];
static struct MMLayer mmLayer[3];
static int mmLayers;
// The floor layer (index in mmLayer, -1: none) and the camera at setup.
static int mmFloor;
static int mmCamX, mmCamY;
static uint16_t mmBlendTop;

static uint8_t mmLabel[MM_BLOCKS * MM_BLOCKS];
static uint16_t mmStack[MM_BLOCKS * MM_BLOCKS];
static struct { uint8_t x0, y0, x1, y1; } mmBox[MM_UNLABELED];
static int mmBw, mmBh, mmLabels;
static int mmRoom, mmRoomAge;
// The picture being rendered (mmRow < 0: none) and the one on screen.
static bool mmHide[MM_UNLABELED];
static int mmRow = -1;
static int mmCropX, mmCropY, mmTw, mmTh, mmStep;
static int mmShowX, mmShowY, mmShowW, mmShowH, mmShowStep;

// Map objects and people (statues, bushes, NPCs) are sprites, not map
// tiles. An actor's sprite (IWRAM, mmAObjs + n * 0x38) holds the OAM
// attributes it shows at +4/+8 and, at +0x28, a pointer to its graphics
// record, whose byte +4 is 3 for people and 5 for the party. The first
// time an actor is on screen its sprite is copied out of VRAM into an
// atlas (one 64x64 cell each), with its offset from the actor's position;
// after that it is drawn wherever the actor is -- unless it should be on
// screen and isn't in OAM (gone: a cut bush, a Psynergy hand, an emote).
#define MM_ACTORS 32
#define MM_CELL_OF(i) ((i) / (MM_ATLAS_W / MM_CELL) * MM_CELL * MM_ATLAS_W + (i) % (MM_ATLAS_W / MM_CELL) * MM_CELL)
#define MM_ATLAS_W 512
#define MM_ATLAS_H 256
#define MM_CELL 64

enum {
	MM_SPRITES_NONE = 0,
	MM_SPRITES_OBJECTS = 1,
	MM_SPRITES_ALL = 2,
};

struct MMActor {
	bool captured;
	bool person;
	int w, h;
	int dx, dy;
};

static C3D_Tex mmSprTex;
static uint16_t* mmSprBuf = NULL;
static bool mmSprOk = false;
static int mmSpriteMode = MM_SPRITES_OBJECTS;
static struct MMActor mmActor[MM_ACTORS];

// The player, redrawn from the live sprite every few frames (it animates).
static C3D_Tex mmPlTex;
static uint16_t* mmPlBuf = NULL;
static bool mmPlOk = false;
static struct MMActor mmPlayer;
static int mmPlayerSlot = 0;

// His picture for the world map: standing facing the camera if he has been
// seen so (else walking that way, else any pose), at full brightness, so
// not one taken mid-fade. mmPlWorldLevel: 0 none, 1 any, 2 walking, 3 still.
static C3D_Tex mmPlWTex;
static uint16_t* mmPlWBuf = NULL;
static bool mmPlWOk = false;
static struct MMActor mmPlWorld;
static int mmPlWorldLevel = 0;

static void _worldInit(void);
static void _worldReset(bool gs2);
static void _logoInit(void);
static void _logoReset(bool gs2);
static void _mtInit(void);

static inline uint16_t _rd16(const uint8_t* m, uint32_t off) {
	return m[off] | (m[off + 1] << 8);
}

static inline int32_t _rd32(const uint8_t* m, uint32_t off) {
	return (int32_t) (m[off] | (m[off + 1] << 8) | (m[off + 2] << 16) | ((uint32_t) m[off + 3] << 24));
}

static bool _texInit(C3D_Tex* tex, uint16_t** buf, int w, int h) {
	if (!C3D_TexInit(tex, w, h, GPU_RGBA5551)) {
		return false;
	}
	C3D_TexSetWrap(tex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
	C3D_TexSetFilter(tex, GPU_LINEAR, GPU_LINEAR);
	*buf = linearMemAlign(w * h * sizeof(uint16_t), 0x80);
	if (!*buf) {
		C3D_TexDelete(tex);
		return false;
	}
	memset(*buf, 0, w * h * sizeof(uint16_t));
	return true;
}

#ifdef GS_PERF_LOG
// Cost breakdown for the log: worst texture upload and sprite pass.
static u64 mmProfUpload, mmProfUploadSum, mmProfCapture;
#endif

static void _texUpload(C3D_Tex* tex, uint16_t* buf, int w, int h) {
#ifdef GS_PERF_LOG
	u64 t0 = svcGetSystemTick();
#endif
	GSPGPU_FlushDataCache(buf, w * h * sizeof(uint16_t));
	C3D_SyncDisplayTransfer(
			(u32*) buf, GX_BUFFER_DIM(w, h),
			tex->data, GX_BUFFER_DIM(w, h),
			GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGB5A1) |
				GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB5A1) |
				GX_TRANSFER_OUT_TILED(1) | GX_TRANSFER_FLIP_VERT(1));
#ifdef GS_PERF_LOG
	u64 t = svcGetSystemTick() - t0;
	mmProfUploadSum += t;
	if (t > mmProfUpload) {
		mmProfUpload = t;
	}
#endif
}

// Golden Sun's windows, text and portraits when they're moved to the bottom
// screen: the renderer composes them (video-software.c, gsUiSplit) straight
// into this texture's upload buffer, a 240x160 picture in 256-texel rows.
// The renderer composes into mmUiBuf and copies each finished frame's rows
// to its display slot (gsDisplay); the texture is uploaded from the slot of
// the frame on screen.
extern uint16_t* gsUiTexRows;
extern bool gsUiRowUsed[160];
static C3D_Tex mmUiTex;
static uint16_t* mmUiBuf = NULL;

void gsUiDraw(C3D_RenderTarget* target) {
	if (!mmUiBuf) {
		return;
	}
	// The latest finished frame; its slot has every UI change up to it.
	static uint32_t uploaded = 0;
	uint32_t rendered = gsFramesRendered;
	const struct GsDisplaySlot* shown = &gsDisplay[rendered & 1];
	bool slots = shown->frame && shown->uiRows;
	const bool* used = slots ? shown->uiRowUsed : gsUiRowUsed;
	int y;
	for (y = 0; y < 160 && !used[y]; ++y) {
	}
	if (y == 160) {
		return;
	}
	if ((int32_t) (gsUiChangedFrame - uploaded) > 0) {
		uploaded = rendered;
		_texUpload(&mmUiTex, slots ? shown->uiRows : mmUiBuf, 256, 256);
	}
	// The GBA screen's place, scaled to the bottom screen's width.
	C3D_FrameDrawOn(target);
	ctrSetViewportSize(320, 240, true);
	ctrActivateTexture(&mmUiTex);
	ctrAddRectEx(0xFFFFFFFF, 0, 13, 320, 213, 0, 0, 240, 160, 0);
	ctrFlushBatch();
}

bool gsMinimapInit(void) {
	if (_texInit(&mmUiTex, &mmUiBuf, 256, 256)) {
		gsUiTexRows = mmUiBuf;
		int s;
		for (s = 0; s < 2; ++s) {
			gsDisplay[s].uiRows = linearMemAlign(256 * 256 * sizeof(uint16_t), 0x80);
			if (gsDisplay[s].uiRows) {
				memset(gsDisplay[s].uiRows, 0, 256 * 256 * sizeof(uint16_t));
			}
		}
		if (!gsDisplay[0].uiRows || !gsDisplay[1].uiRows) {
			for (s = 0; s < 2; ++s) {
				if (gsDisplay[s].uiRows) {
					linearFree(gsDisplay[s].uiRows);
					gsDisplay[s].uiRows = NULL;
				}
			}
		}
	}
	// Linear memory, not VRAM: VRAM is full by now (upscale buffer, eyes),
	// and a few small texture reads per frame don't need it.
	mmTexSize = 512;
	if (!_texInit(&mmTex, &mmBuf, mmTexSize, mmTexSize)) {
		mmTexSize = 256;
		if (!_texInit(&mmTex, &mmBuf, mmTexSize, mmTexSize)) {
			return false;
		}
	}
	mmMax = mmTexSize - 4;
	mmOk = true;
	mmSprOk = _texInit(&mmSprTex, &mmSprBuf, MM_ATLAS_W, MM_ATLAS_H);
	mmPlOk = _texInit(&mmPlTex, &mmPlBuf, MM_CELL, MM_CELL);
	mmPlWOk = _texInit(&mmPlWTex, &mmPlWBuf, MM_CELL, MM_CELL);
	_worldInit();
	_logoInit();
	_mtInit();
	return true;
}

#ifdef GS_PERF_LOG
static bool mmLiveDump = false;
// Time spent this frame writing logs and dumps (not part of the cost).
static u64 mmLogTicks = 0;
static char mmCostLog[16384];
static size_t mmCostLogLen = 0;

void gsMinimapFlushLog(void) {
	if (!mmCostLogLen) {
		return;
	}
	FILE* f = fopen("sdmc:/3ds/mgba/minimap.log", "a");
	if (f) {
		fwrite(mmCostLog, 1, mmCostLogLen, f);
		fclose(f);
	}
	mmCostLogLen = 0;
}

// EWRAM, VRAM, I/O, palette, OAM, IWRAM, back to back, for mmdump.ps1.
static void _dump(struct GBA* gba, const char* path) {
	FILE* f = fopen(path, "wb");
	if (!f) {
		return;
	}
	fwrite(gba->memory.wram, 1, 0x40000, f);
	fwrite(gba->video.vram, 1, 0x18000, f);
	fwrite(gba->memory.io, 1, 0x400, f);
	fwrite(gba->video.palette, 1, 0x400, f);
	fwrite(gba->video.oam.raw, 1, 0x400, f);
	fwrite(gba->memory.iwram, 1, 0x8000, f);
	fclose(f);
}
#endif

void gsMinimapGameLoaded(struct mCore* core, int sprites) {
	struct mGameInfo info;
	memset(&info, 0, sizeof(info));
	mmIsGoldenSun = false;
	if (core->platform(core) == mPLATFORM_GBA) {
		core->getGameInfo(core, &info);
		const struct GBA* gba = core->board;
		mmIsGs2 = gsRomIsGs2(info.code, gba->memory.romSize);
		mmIsGs2Reloaded = gsRomIsGs2Reloaded(info.code, gba->memory.romSize);
		mmIsGoldenSun = gsRomGameOf(info.code, gba->memory.romSize) != GS_GAME_OTHER || mmIsGs2;
	}
	if (mmIsGs2) {
		mmAMap = 0x420;
		mmACam = 0x30E34;
		mmALayers = 0x30E58;
		mmALayerStep = 0x38;
		mmAActors = 0x322F0;
		mmAActorStep = 0x80;
		mmABgPal = 0x342EC;
		mmAObjPal = 0x344AC;
		mmAMenu = 0x3015A; // the menu flag (main.c gsUiGame.menu)
		mmAObjs = 0x03001300;
	} else {
		mmAMap = 0x408;
		mmACam = 0x30DB0;
		mmALayers = 0x30DD0;
		mmALayerStep = 0x30;
		mmAActors = 0x30EC0;
		mmAActorStep = 0x70;
		mmABgPal = 0x33DB8;
		mmAObjPal = 0x33F78;
		mmAMenu = 0x30172;
		mmAObjs = 0x03002000;
	}
	mmSpriteMode = sprites;
	_worldReset(mmIsGs2);
	_logoReset(mmIsGs2);
#ifdef GS_PERF_LOG
	FILE* f = fopen("sdmc:/3ds/mgba/minimap.log", "a");
	if (f) {
		fprintf(f, "loaded code=[%.4s] gs=%d tex=%d sprites=%d atlas=%d player=%d\n", info.code, mmIsGoldenSun,
		        mmOk ? mmTexSize : 0, mmSpriteMode, mmSprOk, mmPlOk);
		fclose(f);
	}
	f = fopen("sdmc:/3ds/mgba/mmdump.on", "r");
	mmLiveDump = f != NULL;
	if (f) {
		fclose(f);
	}
#endif
	mmReady = false;
	mmLabelsOk = false;
	mmSig = 0;
	mmStable = 0;
	mmRoom = 0;
	mmRow = -1;
	memset(mmActor, 0, sizeof(mmActor));
	memset(&mmPlayer, 0, sizeof(mmPlayer));
	memset(&mmPlWorld, 0, sizeof(mmPlWorld));
	mmPlWorldLevel = 0;
}

// The game keeps the area's BG palette at 0x02033DB8 and derives palette
// RAM from it (fades, lightning, color cycling). Use it when it looks
// filled in, else palette RAM as it is now.
static void _snapPalette(struct GBA* gba) {
	const uint8_t* ew = (const uint8_t*) gba->memory.wram;
	int used = 0;
	int i;
	for (i = 0; i < 256; ++i) {
		used += _rd16(ew, mmABgPal + i * 2) != 0;
	}
	if (used < 32) {
		memcpy(mmPal, gba->video.palette, sizeof(mmPal));
		return;
	}
	for (i = 0; i < 256; ++i) {
		mmPal[i] = _rd16(ew, mmABgPal + i * 2);
	}
}

static uint16_t _to5551(uint16_t c) {
	return (uint16_t) (((c & 0x1F) << 11) | (((c >> 5) & 0x1F) << 6) | (((c >> 10) & 0x1F) << 1) | 1);
}

// Layer setup as the game has it now: which BGs are on, their priority
// order (front first), tile format, origin in the grid, and blending.
static void _setup(struct GBA* gba) {
	const uint16_t* io = gba->memory.io;
	mmEw = (const uint8_t*) gba->memory.wram;
	mmVram = (const uint8_t*) gba->video.vram;
	_snapPalette(gba);
	int32_t camX = _rd32(mmEw, mmACam) >> 16;
	int32_t camY = _rd32(mmEw, mmACam + 4) >> 16;
	mmCamX = camX;
	mmCamY = camY;
	mmLayers = 0;
	int l;
	for (l = 0; l < 3; ++l) {
		// Layer l (ground first) is BG(3 - l).
		int bg = 3 - l;
		if (!(io[0] & (0x100 << bg))) {
			continue;
		}
		uint16_t cnt = io[4 + bg];
		// Layer struct: camera at +0/+4, scroll rate (16.16) at +0x10/+0x14.
		int lx = _rd32(mmEw, mmALayers + l * mmALayerStep) >> 16;
		int ly = _rd32(mmEw, mmALayers + 4 + l * mmALayerStep) >> 16;
		struct MMLayer layer = {
			.bg = bg,
			.ox = lx - camX,
			.oy = ly - camY,
			.lx = lx,
			.ly = ly,
			.rx = _rd32(mmEw, mmALayers + 0x10 + l * mmALayerStep),
			.ry = _rd32(mmEw, mmALayers + 0x14 + l * mmALayerStep),
			.charBase = ((cnt >> 2) & 3) * 0x4000,
			.bpp8 = cnt & 0x80,
			.tile = -1,
		};
		// Lower priority value is in front; on a tie, the lower BG.
		int i = mmLayers++;
		while (i > 0) {
			const struct MMLayer* prev = &mmLayer[i - 1];
			int prevPrio = io[4 + prev->bg] & 3;
			if (prevPrio < (cnt & 3) || (prevPrio == (cnt & 3) && prev->bg < bg)) {
				break;
			}
			mmLayer[i] = *prev;
			--i;
		}
		mmLayer[i] = layer;
	}
	mmFloor = -1;
	for (l = mmLayers - 1; l >= 0 && mmFloor < 0; --l) {
		if (mmLayer[l].rx == 0x10000 && mmLayer[l].ry == 0x10000) {
			mmFloor = l;
		}
	}
	uint16_t bldcnt = io[0x50 >> 1];
	mmBlendTop = ((bldcnt >> 6) & 3) == 1 ? bldcnt & 0x3F : 0;
}

// Palette index of one layer at area pixel (x, y); 0 is transparent.
// A parallax layer is drawn as it shows with (x, y) at the screen center
// (camera kept inside the area): its whole picture spread over the area.
static int _parallax(int p, int screen, int size, int cam, int lcam, int32_t rate) {
	int c = p - screen / 2;
	int hi = size > screen ? size - screen : 0;
	c = c < 0 ? 0 : c > hi ? hi : c;
	return lcam + (int) (((int64_t) (c - cam) * rate) >> 16) + (p - c);
}

static int _layerIndex(struct MMLayer* layer, int x, int y) {
	int gx = layer->rx == 0x10000 ? x + layer->ox : _parallax(x, 240, mmW, mmCamX, layer->lx, layer->rx);
	int gy = layer->ry == 0x10000 ? y + layer->oy : _parallax(y, 160, mmH, mmCamY, layer->ly, layer->ry);
	if (gx < 0 || gy < 0 || gx >= 2048 || gy >= 2048) {
		return 0;
	}
	int tile = ((gy >> 3) << 8) | (gx >> 3);
	if (tile != layer->tile) {
		// Block indices go past 1023 (interiors' furniture); bits 14-15 are flags.
		int block = _rd16(mmEw, 0x10000 + ((gy >> 4) * 128 + (gx >> 4)) * 4) & 0xFFF;
		int quad = ((gy >> 3) & 1) * 2 + ((gx >> 3) & 1);
		layer->tile = tile;
		layer->entry = _rd16(mmEw, 0x20000 + block * 8 + quad * 2);
	}
	uint16_t e = layer->entry;
	int px = gx & 7;
	int py = gy & 7;
	if (e & 0x400) {
		px = 7 - px;
	}
	if (e & 0x800) {
		py = 7 - py;
	}
	if (layer->bpp8) {
		uint32_t a = layer->charBase + (e & 0x3FF) * 64 + py * 8 + px;
		return a < 0x10000 ? mmVram[a] : 0;
	}
	uint32_t a = layer->charBase + (e & 0x3FF) * 32 + py * 4 + px / 2;
	int idx = a < 0x10000 ? (mmVram[a] >> ((px & 1) * 4)) & 0xF : 0;
	return idx ? idx + (e >> 12) * 16 : 0;
}

// GBA color of area pixel (x, y), or -1 where every layer is transparent.
// Layers the game alpha blends over the others are its light glows: left
// out, except the bottom one (it is the map itself).
static int _pixel(int x, int y) {
	int i;
	for (i = 0; i < mmLayers; ++i) {
		if (i < mmLayers - 1 && (mmBlendTop & (1 << mmLayer[i].bg))) {
			continue;
		}
		int idx = _layerIndex(&mmLayer[i], x, y);
		if (idx) {
			return mmPal[idx];
		}
	}
	return -1;
}

// A block is part of a room where the floor shows: the backmost layer that
// scrolls with the camera. What other layers draw over the gaps (rims,
// vines hanging into the dark, a parallax backdrop) doesn't join rooms.
static bool _floorVisible(int x, int y) {
	if (x < 0 || y < 0 || x >= mmW || y >= mmH) {
		return false;
	}
	int c;
	if (mmFloor >= 0) {
		int idx = _layerIndex(&mmLayer[mmFloor], x, y);
		c = idx ? mmPal[idx] : -1;
	} else {
		c = _pixel(x, y);
	}
	// Anything but (near) black counts.
	return c >= 0 && ((c & 0x1F) > 1 || ((c >> 5) & 0x1F) > 1 || ((c >> 10) & 0x1F) > 1);
}

static bool _blockVisible(int bx, int by) {
	static const uint8_t points[4][2] = { { 4, 4 }, { 12, 4 }, { 4, 12 }, { 12, 12 } };
	int k;
	for (k = 0; k < 4; ++k) {
		if (_floorVisible(bx * 16 + points[k][0], by * 16 + points[k][1])) {
			return true;
		}
	}
	return false;
}

// Neighbouring visible blocks are one room only where the floor carries on
// across their shared edge (or corner): a room's exit stub ending a few
// pixels short of the next room (two copies of a room stacked in one area)
// doesn't join them.
static bool _blocksJoin(int ax, int ay, int bx, int by) {
	int x = (ax > bx ? ax : bx) * 16;
	int y = (ay > by ? ay : by) * 16;
	int k;
	if (ay == by) {
		for (k = 1; k < 16; k += 2) {
			if (_floorVisible(x - 1, ay * 16 + k) && _floorVisible(x, ay * 16 + k)) {
				return true;
			}
		}
		return false;
	}
	if (ax == bx) {
		for (k = 1; k < 16; k += 2) {
			if (_floorVisible(ax * 16 + k, y - 1) && _floorVisible(ax * 16 + k, y)) {
				return true;
			}
		}
		return false;
	}
	return _floorVisible(ax < bx ? x - 1 : x, ay < by ? y - 1 : y) &&
	       _floorVisible(bx < ax ? x - 1 : x, by < ay ? y - 1 : y);
}

// Splits the area into rooms: 8-connected groups of visible blocks.
static void _findRooms(void) {
	mmBw = (mmW + 15) / 16;
	mmBh = (mmH + 15) / 16;
	memset(mmLabel, 0, sizeof(mmLabel));
	int bx, by;
	for (by = 0; by < mmBh; ++by) {
		for (bx = 0; bx < mmBw; ++bx) {
			if (_blockVisible(bx, by)) {
				mmLabel[by * MM_BLOCKS + bx] = MM_UNLABELED;
			}
		}
	}
	mmLabels = 0;
	for (by = 0; by < mmBh; ++by) {
		for (bx = 0; bx < mmBw; ++bx) {
			if (mmLabel[by * MM_BLOCKS + bx] != MM_UNLABELED || mmLabels + 1 >= MM_UNLABELED) {
				continue;
			}
			int label = ++mmLabels;
			mmBox[label].x0 = mmBox[label].x1 = bx;
			mmBox[label].y0 = mmBox[label].y1 = by;
			int sp = 0;
			mmLabel[by * MM_BLOCKS + bx] = label;
			mmStack[sp++] = by * MM_BLOCKS + bx;
			while (sp) {
				int cell = mmStack[--sp];
				int cx = cell % MM_BLOCKS;
				int cy = cell / MM_BLOCKS;
				if (cx < mmBox[label].x0) {
					mmBox[label].x0 = cx;
				}
				if (cx > mmBox[label].x1) {
					mmBox[label].x1 = cx;
				}
				if (cy < mmBox[label].y0) {
					mmBox[label].y0 = cy;
				}
				if (cy > mmBox[label].y1) {
					mmBox[label].y1 = cy;
				}
				int nx, ny;
				for (ny = cy - 1; ny <= cy + 1; ++ny) {
					for (nx = cx - 1; nx <= cx + 1; ++nx) {
						if (nx < 0 || ny < 0 || nx >= mmBw || ny >= mmBh || mmLabel[ny * MM_BLOCKS + nx] != MM_UNLABELED ||
						    !_blocksJoin(cx, cy, nx, ny)) {
							continue;
						}
						mmLabel[ny * MM_BLOCKS + nx] = label;
						mmStack[sp++] = ny * MM_BLOCKS + nx;
					}
				}
			}
		}
	}
	// Past 254 rooms the rest are left out (never seen in practice).
	int i;
	for (i = 0; i < MM_BLOCKS * MM_BLOCKS; ++i) {
		if (mmLabel[i] == MM_UNLABELED) {
			mmLabel[i] = 0;
		}
	}
}

// Room at the player's position, looking up to two blocks around it (the
// player can stand on a black doorway).
static int _roomAt(int x, int y) {
	int bx = x >> 4;
	int by = y >> 4;
	int r;
	for (r = 0; r <= 2; ++r) {
		int nx, ny;
		for (ny = by - r; ny <= by + r; ++ny) {
			for (nx = bx - r; nx <= bx + r; ++nx) {
				if (nx < 0 || ny < 0 || nx >= mmBw || ny >= mmBh) {
					continue;
				}
				int label = mmLabel[ny * MM_BLOCKS + nx];
				if (label) {
					return label;
				}
			}
		}
	}
	return 0;
}

// Composites the player's room (its bounding box plus one block) into the
// texture, as finely as it fits. Spread over frames so it never costs a
// frame; the old picture stays up meanwhile.
static void _renderBegin(struct GBA* gba) {
	_snapPalette(gba);
	int x0 = mmBox[mmRoom].x0 > 0 ? mmBox[mmRoom].x0 - 1 : 0;
	int y0 = mmBox[mmRoom].y0 > 0 ? mmBox[mmRoom].y0 - 1 : 0;
	int x1 = mmBox[mmRoom].x1 + 1 < mmBw ? mmBox[mmRoom].x1 + 1 : mmBw - 1;
	int y1 = mmBox[mmRoom].y1 + 1 < mmBh ? mmBox[mmRoom].y1 + 1 : mmBh - 1;
	mmCropX = x0 * 16;
	mmCropY = y0 * 16;
	int right = (x1 + 1) * 16 < mmW ? (x1 + 1) * 16 : mmW;
	int bottom = (y1 + 1) * 16 < mmH ? (y1 + 1) * 16 : mmH;
	// Within the camera's bounds (when they make sense).
	if (mmBoundX1 - mmBoundX0 >= 16 && mmBoundY1 - mmBoundY0 >= 16) {
		if (mmCropX < mmBoundX0) {
			mmCropX = mmBoundX0;
		}
		if (mmCropY < mmBoundY0) {
			mmCropY = mmBoundY0;
		}
		if (right > mmBoundX1) {
			right = mmBoundX1;
		}
		if (bottom > mmBoundY1) {
			bottom = mmBoundY1;
		}
		if (right - mmCropX < 16 || bottom - mmCropY < 16) {
			// The room box and the bounds hardly overlap: the bounds alone.
			mmCropX = mmBoundX0;
			mmCropY = mmBoundY0;
			right = mmBoundX1;
			bottom = mmBoundY1;
		}
	}
	int cw = right - mmCropX;
	int ch = bottom - mmCropY;
	int big = cw > ch ? cw : ch;
	mmStep = (big + mmMax - 1) / mmMax;
	mmTw = cw / mmStep;
	mmTh = ch / mmStep;

	// Other rooms reaching into the box are blanked; ones wholly inside it
	// (islands within a cave, say) are kept.
	int i;
	for (i = 1; i <= mmLabels; ++i) {
		mmHide[i] = i != mmRoom && (mmBox[i].x0 < mmBox[mmRoom].x0 || mmBox[i].x1 > mmBox[mmRoom].x1 ||
		                            mmBox[i].y0 < mmBox[mmRoom].y0 || mmBox[i].y1 > mmBox[mmRoom].y1);
	}
	mmHide[0] = false;
	memset(mmBuf, 0, mmTexSize * mmTexSize * sizeof(uint16_t));
	mmRow = 0;
}

// Renders the next rows; true once the picture is done and uploaded.
static bool _renderRows(void) {
	uint16_t backdrop = _to5551(mmPal[0]);
	int rows = MM_SAMPLES_PER_FRAME / mmTw;
	if (rows < 1) {
		rows = 1;
	}
	int end = mmRow + rows < mmTh ? mmRow + rows : mmTh;
	int u, v;
	for (v = mmRow; v < end; ++v) {
		int y = mmCropY + v * mmStep + mmStep / 2;
		for (u = 0; u < mmTw; ++u) {
			int x = mmCropX + u * mmStep + mmStep / 2;
			int c = mmHide[mmLabel[(y >> 4) * MM_BLOCKS + (x >> 4)]] ? -1 : _pixel(x, y);
			mmBuf[v * mmTexSize + u] = c >= 0 ? _to5551(c) : backdrop;
		}
	}
	mmRow = end;
	if (mmRow < mmTh) {
		return false;
	}
	mmRow = -1;
	for (v = mmMax; v < mmTexSize; ++v) {
		for (u = mmMax; u < mmTexSize; ++u) {
			mmBuf[v * mmTexSize + u] = 0xFFFF;
		}
	}
	_texUpload(&mmTex, mmBuf, mmTexSize, mmTexSize);
	mmShowX = mmCropX;
	mmShowY = mmCropY;
	mmShowW = mmTw;
	mmShowH = mmTh;
	mmShowStep = mmStep;
	return true;
}

// Where actor i stands on the map picture: its map Y (+0xC) minus its
// height (+8) -- areas with terraces (Vale) put people at height 160.
static int _actorY(const uint8_t* ew, int i) {
	return (_rd32(ew, mmAActors + i * mmAActorStep + 0xC) - _rd32(ew, mmAActors + i * mmAActorStep + 8)) >> 16;
}

// IWRAM offset of actor i's sprite, or 0 if it has none.
static uint32_t _actorSprite(const uint8_t* ew, int i) {
	uint32_t obj = (uint32_t) _rd32(ew, mmAActors + i * mmAActorStep + 0x4C);
	if (obj < mmAObjs || obj >= mmAObjs + 0x2000 || (obj - mmAObjs) % 0x38) {
		return 0;
	}
	return obj - 0x03000000;
}

// Graphics type of a sprite: 3 for people, 5 for the party, others for
// objects; -1 if unknown.
static int _spriteType(const uint8_t* iw, uint32_t obj) {
	uint32_t gfx = (uint32_t) _rd32(iw, obj + 0x28);
	if (gfx < 0x03000000 || gfx >= 0x03007FF8) {
		return -1;
	}
	return iw[gfx - 0x03000000 + 4];
}

static bool _isPerson(const uint8_t* iw, uint32_t obj) {
	int type = _spriteType(iw, obj);
	return type == 3 || type == 5;
}

static bool _tileInOam(const uint16_t* oam, int tile);

// The player: the shown party member nearest the middle of the camera
// (slot 0 in every area seen so far, but scenes keep hidden party members
// around and move the camera). Keeps `current` if none is shown.
static int _findPlayer(struct GBA* gba, int camX, int camY, int current) {
	const uint8_t* ew = (const uint8_t*) gba->memory.wram;
	const uint8_t* iw = (const uint8_t*) gba->memory.iwram;
	int best = current;
	int bestDist = 0x7FFFFFFF;
	int i;
	// Slot 0 has been the player in every area and scene looked at; other
	// party members around (scenes) must not take over while it is there.
	uint32_t first = _actorSprite(ew, 0);
	if (first && _spriteType(iw, first) == 5) {
		return 0;
	}
	for (i = 0; i < MM_ACTORS; ++i) {
		uint32_t obj = _actorSprite(ew, i);
		if (!obj || _spriteType(iw, obj) != 5 || !_tileInOam(gba->video.oam.raw, _rd16(iw, obj + 8) & 0x3FF)) {
			continue;
		}
		int dx = (_rd32(ew, mmAActors + i * mmAActorStep + 4) >> 16) - (camX + 120);
		int dy = _actorY(ew, i) - (camY + 80);
		int dist = dx * dx + dy * dy;
		if (dist < bestDist) {
			best = i;
			bestDist = dist;
		}
	}
	return best;
}

// Whether a sprite using `tile` is shown at all this frame.
static bool _tileInOam(const uint16_t* oam, int tile) {
	int k;
	for (k = 0; k < 128; ++k) {
		if ((oam[k * 4] & 0x300) != 0x200 && (oam[k * 4 + 2] & 0x3FF) == tile) {
			return true;
		}
	}
	return false;
}

static const uint8_t mmObjSizes[3][4][2] = {
	{ { 8, 8 }, { 16, 16 }, { 32, 32 }, { 64, 64 } },
	{ { 16, 8 }, { 32, 8 }, { 32, 16 }, { 64, 32 } },
	{ { 8, 16 }, { 8, 32 }, { 16, 32 }, { 32, 64 } },
};

// Copies the sprite with OAM attributes a0-a2 into `dst` (row stride
// `stride`), if it is on screen now; fills in its size and its offset from
// the point (ax, ay) of the area (camera at camX, camY). Colors from the
// area's base OBJ palette if `basePal`, else palette RAM. Returns 0 if it
// isn't on screen, 1 if `dst` already held exactly this picture, 2 if it
// changed (only then does the texture need uploading again).
static int _grabAttrs(struct GBA* gba, uint16_t a0, uint16_t a1, uint16_t a2, int ax, int ay, int camX, int camY,
                      uint16_t* dst, int stride, struct MMActor* out, bool basePal) {
	const uint8_t* objVram = (const uint8_t*) gba->video.vram + 0x10000;
	const uint16_t* oam = gba->video.oam.raw;
	int w = mmObjSizes[a0 >> 14][a1 >> 14][0];
	int h = mmObjSizes[a0 >> 14][a1 >> 14][1];
	int sx = a1 & 0x1FF;
	int sy = a0 & 0xFF;
	bool hflip = a1 & 0x1000;
	bool vflip = a1 & 0x2000;
	if (a0 & 0x100) {
		// Affine (the game sways bushes, mirrors people this way): flips
		// from the matrix signs, the scale ignored; double size centers.
		int matrix = (a1 >> 9) & 0x1F;
		hflip = (int16_t) oam[matrix * 16 + 3] < 0;
		vflip = (int16_t) oam[matrix * 16 + 15] < 0;
		if (a0 & 0x200) {
			sx += w / 2;
			sy += h / 2;
		}
	}
	if (sx >= 240) {
		sx -= 512;
	}
	if (sy >= 160) {
		sy -= 256;
	}
	if (sx + w <= 0 || sy + h <= 0 || sx >= 240 || sy >= 160) {
		return 0;
	}
	// Like the BG one, the game keeps the area's OBJ palettes 0-13 at
	// 0x02033F78 and fades palette RAM from them: use them when filled in,
	// or a grab during the fade out of a town comes out black.
	static uint16_t objPal[256];
	const uint8_t* ew = (const uint8_t*) gba->memory.wram;
	memcpy(objPal, gba->video.palette + 256, sizeof(objPal));
	int used = 0;
	int i;
	for (i = 1; i < 224; ++i) {
		used += _rd16(ew, mmAObjPal + i * 2) != 0;
	}
	if (basePal && used >= 32) {
		for (i = 0; i < 224; ++i) {
			objPal[i] = _rd16(ew, mmAObjPal + i * 2);
		}
	}
	bool bpp8 = a0 & 0x2000;
	bool map1d = gba->memory.io[0] & 0x40;
	int tile = a2 & 0x3FF;
	int bank = a2 >> 12;
	int x, y;
	static uint16_t pic[MM_CELL * MM_CELL];
	memset(pic, 0, sizeof(pic));
	uint16_t lit = 0;
	for (y = 0; y < h; ++y) {
		int py = vflip ? h - 1 - y : y;
		for (x = 0; x < w; ++x) {
			int px = hflip ? w - 1 - x : x;
			int step = bpp8 ? 2 : 1;
			int t = map1d ? tile + ((py >> 3) * (w >> 3) + (px >> 3)) * step : tile + (py >> 3) * 32 + (px >> 3) * step;
			int idx;
			if (bpp8) {
				idx = objVram[(t * 32 + (py & 7) * 8 + (px & 7)) & 0x7FFF];
			} else {
				idx = (objVram[(t * 32 + (py & 7) * 4 + (px & 7) / 2) & 0x7FFF] >> ((px & 1) * 4)) & 0xF;
				if (idx) {
					idx += bank * 16;
				}
			}
			pic[y * MM_CELL + x] = idx ? _to5551(objPal[idx]) : 0;
			lit |= idx ? objPal[idx] & 0x7FFF : 0;
		}
	}
	// All black: faded out anyway; keep the last picture.
	if (!lit) {
		return 0;
	}
	int result = 1;
	for (y = 0; y < MM_CELL; ++y) {
		if (memcmp(&dst[y * stride], &pic[y * MM_CELL], MM_CELL * sizeof(uint16_t))) {
			memcpy(&dst[y * stride], &pic[y * MM_CELL], MM_CELL * sizeof(uint16_t));
			result = 2;
		}
	}
	out->captured = true;
	out->w = w;
	out->h = h;
	out->dx = camX + sx - ax;
	out->dy = camY + sy - ay;
	return result;
}

// The same for the actor whose sprite record is at IWRAM `obj`, at (ax, ay).
static int _grabSprite(struct GBA* gba, uint32_t obj, int ax, int ay, int camX, int camY, uint16_t* dst, int stride,
                       struct MMActor* out) {
	const uint8_t* iw = (const uint8_t*) gba->memory.iwram;
	const uint16_t* oam = gba->video.oam.raw;
	uint16_t a0 = _rd16(iw, obj + 4);
	uint16_t a1 = _rd16(iw, obj + 6);
	uint16_t a2 = _rd16(iw, obj + 8);
	if ((a0 & 0x300) == 0x200 || (a0 >> 14) == 3) {
		return 0;
	}
	// Off-screen actors keep stale attributes (often 0, 0, and the player's
	// tiles): only trust them if this very sprite is in OAM now.
	int k;
	for (k = 0; k < 128; ++k) {
		if (oam[k * 4] == a0 && oam[k * 4 + 1] == a1 && oam[k * 4 + 2] == a2) {
			break;
		}
	}
	if (k == 128) {
		return 0;
	}
	int result = _grabAttrs(gba, a0, a1, a2, ax, ay, camX, camY, dst, stride, out, true);
	if (result) {
		out->person = _isPerson(iw, obj);
	}
	return result;
}

// Copies the sprites of actors on screen into the atlas, again and again
// (people turn, change clothes, or a slot gets reused by someone else in
// a scene): a few per frame, going round the actor slots, so no frame
// pays for all of them.
#define MM_GRABS_PER_FRAME 2

// Brightest channel (0-31) of a cell's opaque pixels.
static int _brightest(const uint16_t* cell) {
	int best = 0;
	int i;
	for (i = 0; i < MM_CELL * MM_CELL; ++i) {
		uint16_t c = cell[i];
		if (c & 1) {
			int m = c >> 11;
			m = ((c >> 6) & 31) > m ? (c >> 6) & 31 : m;
			m = ((c >> 1) & 31) > m ? (c >> 1) & 31 : m;
			best = m > best ? m : best;
		}
	}
	return best;
}

static void _captureSprites(struct GBA* gba, int camX, int camY) {
	const uint8_t* ew = (const uint8_t*) gba->memory.wram;
	static int next;
	bool dirty = false;
	int grabs = 0;
	int n;
	for (n = 0; n < MM_ACTORS && grabs < MM_GRABS_PER_FRAME; ++n) {
		int i = (next + n) % MM_ACTORS;
		uint32_t obj = _actorSprite(ew, i);
		// People aren't drawn in "Objects" mode: no need to copy them.
		if (i == mmPlayerSlot || !obj ||
		    (mmSpriteMode != MM_SPRITES_ALL && _isPerson((const uint8_t*) gba->memory.iwram, obj))) {
			continue;
		}
		uint16_t* cell = &mmSprBuf[MM_CELL_OF(i)];
		int result = _grabSprite(gba, obj, _rd32(ew, mmAActors + i * mmAActorStep + 4) >> 16, _actorY(ew, i), camX, camY, cell,
		                         MM_ATLAS_W, &mmActor[i]);
		grabs += result != 0;
		dirty |= result == 2;
	}
	next = (next + n) % MM_ACTORS;
	if (dirty) {
		_texUpload(&mmSprTex, mmSprBuf, MM_ATLAS_W, MM_ATLAS_H);
	}
}

// Draws the captured actors in the room on screen; `f` is screen pixels
// per map pixel and (ox, oy) where the map's (mmShowX, mmShowY) lands.
static void _drawSprites(struct GBA* gba, float ox, float oy, float f, int camX, int camY) {
	const uint8_t* ew = (const uint8_t*) gba->memory.wram;
	const uint8_t* iw = (const uint8_t*) gba->memory.iwram;
	bool any = false;
	int i;
	for (i = 0; i < MM_ACTORS; ++i) {
		uint32_t obj = _actorSprite(ew, i);
		if (i == mmPlayerSlot || !mmActor[i].captured || !obj || (mmActor[i].person && mmSpriteMode != MM_SPRITES_ALL)) {
			continue;
		}
		int ax = _rd32(ew, mmAActors + i * mmAActorStep + 4) >> 16;
		int ay = _actorY(ew, i);
		if (ax < 0 || ay < 0 || ax >= mmW || ay >= mmH || mmHide[mmLabel[(ay >> 4) * MM_BLOCKS + (ax >> 4)]]) {
			continue;
		}
		int sx = ax + mmActor[i].dx - camX;
		int sy = ay + mmActor[i].dy - camY;
		if (sx + mmActor[i].w > 0 && sy + mmActor[i].h > 0 && sx < 240 && sy < 160 &&
		    !_tileInOam(gba->video.oam.raw, _rd16(iw, obj + 8) & 0x3FF)) {
			continue;
		}
		if (!any) {
			ctrActivateTexture(&mmSprTex);
			any = true;
		}
		ctrAddRectEx(0xFFFFFFFF,
		             (int) (ox + (ax + mmActor[i].dx - mmShowX) * f), (int) (oy + (ay + mmActor[i].dy - mmShowY) * f),
		             (int) (mmActor[i].w * f + 0.5f), (int) (mmActor[i].h * f + 0.5f),
		             i % (MM_ATLAS_W / MM_CELL) * MM_CELL, i / (MM_ATLAS_W / MM_CELL) * MM_CELL,
		             mmActor[i].w, mmActor[i].h, 0);
	}
}

// The world map (video mode 2). Its full picture isn't in memory while
// walking, but the game's own map screen (R) shows the whole continent as
// BG1 alone (mode 0, BG0 text + BG1 8bpp, BG1CNT 0x0682): that is copied
// the first time it's open (and again whenever it changes), kept on SD so
// later sessions have it, and shown while walking with the player placed
// where the map screen puts its white dot (4x4, centered 1.5 px in):
// (floor(X * 15 / 256) - 242, floor(Z * 5 / 128) - 16) from his world
// position at 0x02030CCC / 0x02030CD4 (16.16), exact on five samples from
// Bilibin to Imil (STATUS.md, 2026-10-26).
#define MM_WORLD_W 240
#define MM_WORLD_H 160
#define MM_WORLD_TEX 256
// The world map's own picture: Golden Sun's 240x160, La Edad Perdida's twice
// that each way (the same 15/256 and 5/128 per world unit over a world twice
// as big; its map screen scrolls over it, the visible part copied each time).
#define MM_WTEX 512
static int mmWW = MM_WORLD_W, mmWH = MM_WORLD_H;
// The world's own period (the player's position wraps over it): Golden
// Sun's picture is the world; La Edad Perdida's map screen picture is
// bigger than its world (480 x 320 world pixels, the picture 512 x 384: its
// map screen scrolls BG1 up to x 272, y 224; measured 2026-11-29, the
// southern continent's coast was cut off at 320 rows).
static int mmWPW = MM_WORLD_W, mmWPH = MM_WORLD_H;
static bool mmWorldDirty = false;
#define MM_WORLD_FILE "sdmc:/3ds/mgba/gs_worldmap.bin"
#define MM_WORLD_MAGIC 0x4D575347 // "GSWM"
static const char* mmWorldFile = MM_WORLD_FILE;

static C3D_Tex mmWorldTex;
static uint16_t* mmWorldBuf = NULL;
static bool mmWorldOk = false;
static bool mmWorldHave = false;
// Frames since the world map was last walked on, and the map screen has
// been open for.
static int mmWorldSince = 0x10000;
static int mmWorldMenuFrames = 0;
// The picture changed: upload it.
static void _worldUpload(void) {
	_texUpload(&mmWorldTex, mmWorldBuf, MM_WTEX, MM_WTEX);
}

static void _worldLoad(void) {
	FILE* f = fopen(mmWorldFile, "rb");
	if (!f) {
		return;
	}
	uint32_t magic = 0;
	bool ok = fread(&magic, sizeof(magic), 1, f) == 1 && magic == MM_WORLD_MAGIC;
	// A picture saved at the world's size by builds before La Edad Perdida's
	// was known to be bigger goes in its top-left corner (the rest is filled
	// as the map screen shows it).
	fseek(f, 0, SEEK_END);
	long size = ftell(f);
	fseek(f, sizeof(magic), SEEK_SET);
	int w = mmWW, h = mmWH;
	if (size == (long) (sizeof(magic) + mmWPW * mmWPH * sizeof(uint16_t))) {
		w = mmWPW;
		h = mmWPH;
	}
	int y;
	for (y = 0; ok && y < h; ++y) {
		ok = fread(&mmWorldBuf[y * MM_WTEX], sizeof(uint16_t), w, f) == (size_t) w;
	}
	fclose(f);
	if (ok) {
		_worldUpload();
		mmWorldHave = true;
	}
}

static void _worldInit(void) {
	mmWorldOk = _texInit(&mmWorldTex, &mmWorldBuf, MM_WTEX, MM_WTEX);
	if (!mmWorldOk) {
		return;
	}
	// Sharp pixels, as the game's map screen shows it (filtering blurred it).
	C3D_TexSetFilter(&mmWorldTex, GPU_NEAREST, GPU_NEAREST);
	// Solid white past the picture, sampled (and tinted) for the dot.
	int x, y;
	for (y = MM_WTEX - 4; y < MM_WTEX; ++y) {
		for (x = MM_WTEX - 4; x < MM_WTEX; ++x) {
			mmWorldBuf[y * MM_WTEX + x] = 0xFFFF;
		}
	}
}

// The game's picture, on each game load: from the SD card, where it is saved
// the first time the game's map screen is opened (no picture from the game
// ships with the emulator).
static void _worldSave(void);
static void _worldReset(bool gs2) {
	if (!mmWorldOk) {
		return;
	}
	// Also run when the game resumes (closing the settings menu): what La
	// Edad Perdida's map screen showed since the last save is written first,
	// or reloading the file would lose it.
	if (mmWorldDirty) {
		mmWorldDirty = false;
		_worldSave();
	}
	mmWPW = gs2 ? MM_WORLD_W * 2 : MM_WORLD_W;
	mmWPH = gs2 ? MM_WORLD_H * 2 : MM_WORLD_H;
	mmWW = gs2 ? 512 : MM_WORLD_W;
	mmWH = gs2 ? 384 : MM_WORLD_H;
	mmWorldFile = !gs2 ? MM_WORLD_FILE : mmIsGs2Reloaded ? "sdmc:/3ds/mgba/gs2r_worldmap.bin" : "sdmc:/3ds/mgba/gs2_worldmap.bin";
	mmWorldHave = false;
	mmWorldDirty = false;
	int y;
	for (y = 0; y < MM_WTEX - 4; ++y) {
		memset(&mmWorldBuf[y * MM_WTEX], 0, MM_WTEX * sizeof(uint16_t));
	}
	_worldUpload();
	_worldLoad();
}

static void _worldSave(void) {
	FILE* f = fopen(mmWorldFile, "wb");
	if (!f) {
		return;
	}
	uint32_t magic = MM_WORLD_MAGIC;
	fwrite(&magic, sizeof(magic), 1, f);
	int y;
	for (y = 0; y < mmWH; ++y) {
		fwrite(&mmWorldBuf[y * MM_WTEX], sizeof(uint16_t), mmWW, f);
	}
	fclose(f);
}

// Is the game's map screen up? Only right after walking the world map,
// so other mode 0 screens can't be mistaken for it.
static bool _worldMenu(struct GBA* gba) {
	const uint16_t* io = gba->memory.io;
	// La Edad Perdida's map screen BG1 is 256x512 (BG1CNT 0x8682).
	return mmWorldSince < 600 && (io[0] & 7) == 0 && (io[0] & 0xF00) == 0x300 && io[5] == (mmIsGs2 ? 0x8682 : 0x0682);
}

// Copies BG1 of the map screen; saves it if it differs from what we had.
// La Edad Perdida's scrolls: the part on screen goes where the scroll puts
// it in the whole picture, and the file is written once the screen closes.
static void _worldCapture(struct GBA* gba) {
	const uint16_t* io = gba->memory.io;
	const uint8_t* vram = (const uint8_t*) gba->video.vram;
	const uint16_t* pal = gba->video.palette;
	uint16_t cnt = io[5];
	uint32_t screenBase = ((cnt >> 8) & 0x1F) * 0x800;
	uint32_t charBase = ((cnt >> 2) & 3) * 0x4000;
	int hofs = io[0x14 >> 1] & 0x1FF;
	int vofs = io[0x16 >> 1] & 0x1FF;
	int wrapY = cnt & 0x8000 ? 0x1FF : 0xFF;
	int ox = mmIsGs2 ? hofs : 0;
	int oy = mmIsGs2 ? vofs : 0;
	bool changed = !mmWorldHave;
	int x, y;
	for (y = 0; y < MM_WORLD_H && y + oy < mmWH; ++y) {
		for (x = 0; x < MM_WORLD_W && x + ox < mmWW; ++x) {
			int tx = (x + hofs) & 0xFF;
			int ty = (y + vofs) & wrapY;
			uint16_t e = _rd16(vram, screenBase + ((ty >> 3) * 32 + (tx >> 3)) * 2);
			int px = e & 0x400 ? 7 - (tx & 7) : tx & 7;
			int py = e & 0x800 ? 7 - (ty & 7) : ty & 7;
			int idx;
			if (cnt & 0x80) {
				uint32_t a = charBase + (e & 0x3FF) * 64 + py * 8 + px;
				idx = a < 0x10000 ? vram[a] : 0;
			} else {
				uint32_t a = charBase + (e & 0x3FF) * 32 + py * 4 + px / 2;
				idx = a < 0x10000 ? (vram[a] >> ((px & 1) * 4)) & 0xF : 0;
				if (idx) {
					idx += (e >> 12) * 16;
				}
			}
			uint16_t c = _to5551(pal[idx]);
			uint16_t* dst = &mmWorldBuf[(y + oy) * MM_WTEX + x + ox];
			if (*dst != c) {
				*dst = c;
				changed = true;
			}
		}
	}
	if (changed) {
		_worldUpload();
		mmWorldHave = true;
		if (mmIsGs2) {
			mmWorldDirty = true;
		} else {
			_worldSave();
		}
	}
}

// Walking the world map he is the 32x32 sprite the game keeps at (104, 70),
// feet at about (120, 100): copied live every 4 frames, like in town, with
// palette RAM (0x02033F78 isn't his palette out here); grabs taken during
// a fade (dim) are dropped.
static void _worldGrabPlayer(struct GBA* gba) {
	static int frames;
	static uint16_t cell[MM_CELL * MM_CELL];
	if (!mmPlWOk || ++frames < 4) {
		return;
	}
	frames = 0;
	const uint16_t* oam = gba->video.oam.raw;
	int k;
	for (k = 0; k < 128; ++k) {
		uint16_t a0 = oam[k * 4];
		uint16_t a1 = oam[k * 4 + 1];
		if ((a0 & 0x300) != 0x200 && (a0 & 0xFF) == 70 && (a1 & 0x1FF) == 104 && (a0 >> 14) == 0 && (a1 >> 14) == 2) {
			break;
		}
	}
	struct MMActor info;
	if (k == 128 || !_grabAttrs(gba, oam[k * 4], oam[k * 4 + 1], oam[k * 4 + 2], 120, 100, 0, 0, cell, MM_CELL, &info,
	                            false) ||
	    _brightest(cell) < 24) {
		return;
	}
	if (memcmp(mmPlWBuf, cell, sizeof(cell))) {
		memcpy(mmPlWBuf, cell, sizeof(cell));
		_texUpload(&mmPlWTex, mmPlWBuf, MM_CELL, MM_CELL);
	}
	mmPlWorld = info;
}

static void _worldDraw(struct GBA* gba, C3D_RenderTarget* target) {
	const uint8_t* ew = (const uint8_t*) gba->memory.wram;
	// The world is 4096 x 4096 units across the 240 x 160 picture (wrapping).
	// La Edad Perdida: twice that, position at 0x02030D50 / 0x02030D58, its
	// map screen's dot at (floor(X * 15 / 256) - 336, floor(Z * 5 / 128) - 128)
	// on three samples within a pixel (STATUS.md, 2026-11-11).
	float mapX, mapY;
	if (mmIsGs2) {
		mapX = _rd32(ew, 0x30D50) / 65536.0f * 15 / 256 - 334.5f;
		mapY = _rd32(ew, 0x30D58) / 65536.0f * 5 / 128 - 126.5f;
	} else {
		mapX = _rd32(ew, 0x30CCC) / 65536.0f * 15 / 256 - 240.5f;
		mapY = _rd32(ew, 0x30CD4) / 65536.0f * 5 / 128 - 14.5f;
	}
	mapX -= floorf(mapX / mmWPW) * mmWPW;
	mapY -= floorf(mapY / mmWPH) * mmWPH;
	// Fitted (4:3 screen, 3:2 picture) or, zoomed, twice that around him.
	float scale = 240.0f / mmWH;
	if (320.0f / mmWW < scale) {
		scale = 320.0f / mmWW;
	}
	if (mmZoom) {
		scale *= 2;
	}
	float dw = mmWW * scale;
	float dh = mmWH * scale;
	float dx = (320 - dw) / 2;
	float dy = (240 - dh) / 2;
	if (dw > 320) {
		dx = 160 - mapX * scale;
		dx = dx > 0 ? 0 : dx < 320 - dw ? 320 - dw : dx;
	}
	if (dh > 240) {
		dy = 120 - mapY * scale;
		dy = dy > 0 ? 0 : dy < 240 - dh ? 240 - dh : dy;
	}
	C3D_FrameDrawOn(target);
	ctrSetViewportSize(320, 240, true);
	ctrActivateTexture(&mmWorldTex);
	ctrAddRectEx(0xFFFFFFFF, (int) dx, (int) dy, (int) dw, (int) dh, 0, 0, mmWW, mmWH, 0);
	float px = dx + mapX * scale;
	float py = dy + mapY * scale;
	if (mmPlWorld.captured) {
		// His town sprite, feet on the spot, at a fixed readable size.
		float pf = 0.6f;
		ctrActivateTexture(&mmPlWTex);
		ctrAddRectEx(0xFFFFFFFF, (int) (px + mmPlWorld.dx * pf), (int) (py + mmPlWorld.dy * pf),
		             (int) (mmPlWorld.w * pf + 0.5f), (int) (mmPlWorld.h * pf + 0.5f), 0, 0, mmPlWorld.w, mmPlWorld.h,
		             0);
	} else {
		// Not seen in a town yet this session: a red dot, outlined (the
		// white corner of the picture's texture, tinted).
		int t = MM_WTEX - 4;
		ctrActivateTexture(&mmWorldTex);
		ctrAddRectEx(0xFF000000, (int) px - 4, (int) py - 4, 8, 8, t, t, 4, 4, 0);
		ctrAddRectEx(0xFF2020FF, (int) px - 3, (int) py - 3, 6, 6, t, t, 4, 4, 0);
	}
	ctrFlushBatch();
}

// The game's logo, shown on the bottom screen behind battles' windows and
// while an area's map is being built. Copied from the start menu (after
// the title screen's Start: map ID 1, mode 0, the logo alone on BG2, 8bpp,
// BG2CNT 0x0681) into a 240x160 picture, and kept on SD like the world map.
#define MM_LOGO_FILE "sdmc:/3ds/mgba/gs_logo.bin"
#define MM_LOGO_MAGIC 0x474C5347 // "GSLG"

static C3D_Tex mmLogoTex;
static uint16_t* mmLogoBuf = NULL;
static bool mmLogoOk = false;
static bool mmLogoHave = false;
static int mmLogoFrames = 0;
// What the texture gets: the logo with our "3D" over its TM (gs-mark3d.h).
// mmLogoBuf keeps the start menu's picture as captured, so the comparison
// with the next capture and the SD copy stay unmarked.
static uint16_t* mmLogoShow = NULL;
// Each game's own (La Edad Perdida's start menu is laid out the same way).
static const char* mmLogoFile = MM_LOGO_FILE;

static void _logoUpload(void) {
	uint16_t* src = mmLogoBuf;
	if (mmLogoShow) {
		memcpy(mmLogoShow, mmLogoBuf, MM_WORLD_TEX * MM_WORLD_TEX * sizeof(uint16_t));
		gsMarkLogo(mmLogoShow, MM_WORLD_TEX, true);
		src = mmLogoShow;
	}
	_texUpload(&mmLogoTex, src, MM_WORLD_TEX, MM_WORLD_TEX);
}

static void _logoLoad(void) {
	FILE* f = fopen(mmLogoFile, "rb");
	if (!f) {
		return;
	}
	uint32_t magic = 0;
	bool ok = fread(&magic, sizeof(magic), 1, f) == 1 && magic == MM_LOGO_MAGIC;
	int y;
	for (y = 0; ok && y < MM_WORLD_H; ++y) {
		ok = fread(&mmLogoBuf[y * MM_WORLD_TEX], sizeof(uint16_t), MM_WORLD_W, f) == MM_WORLD_W;
	}
	fclose(f);
	if (ok) {
		_logoUpload();
		mmLogoHave = true;
	}
}

// On each game load: that game's logo, if it was captured before.
static void _logoReset(bool gs2) {
	if (!mmLogoOk) {
		return;
	}
	mmLogoFile = !gs2 ? MM_LOGO_FILE : mmIsGs2Reloaded ? "sdmc:/3ds/mgba/gs2r_logo.bin" : "sdmc:/3ds/mgba/gs2_logo.bin";
	mmLogoHave = false;
	mmLogoFrames = 0;
	_logoLoad();
}

static void _logoInit(void) {
	mmLogoOk = _texInit(&mmLogoTex, &mmLogoBuf, MM_WORLD_TEX, MM_WORLD_TEX);
	if (!mmLogoOk) {
		return;
	}
	mmLogoShow = linearMemAlign(MM_WORLD_TEX * MM_WORLD_TEX * sizeof(uint16_t), 0x80);
	_logoLoad();
}

// On the start menu: BG2 is copied once it has settled (it fades in), and
// saved if it differs from what we had.
static void _logoCapture(struct GBA* gba) {
	const uint8_t* ew = (const uint8_t*) gba->memory.wram;
	const uint16_t* io = gba->memory.io;
	bool menu = _rd16(ew, mmAMap) == 1 && (io[0] & 7) == 0 && (io[0] & 0x400) && io[6] == 0x0681;
	if (!mmLogoOk || !menu) {
		mmLogoFrames = 0;
		return;
	}
	// Again every half second while it stays up: a copy during its fade-in
	// came out dim (only a change is written).
	if (++mmLogoFrames < 60 || mmLogoFrames % 30) {
		return;
	}
	const uint8_t* vram = (const uint8_t*) gba->video.vram;
	const uint16_t* pal = gba->video.palette;
	uint32_t screenBase = ((io[6] >> 8) & 0x1F) * 0x800;
	uint32_t charBase = ((io[6] >> 2) & 3) * 0x4000;
	int hofs = io[0x18 >> 1];
	int vofs = io[0x1A >> 1];
	bool changed = !mmLogoHave;
	int x, y;
	for (y = 0; y < MM_WORLD_H; ++y) {
		for (x = 0; x < MM_WORLD_W; ++x) {
			int tx = (x + hofs) & 0xFF;
			int ty = (y + vofs) & 0xFF;
			uint16_t e = _rd16(vram, screenBase + ((ty >> 3) * 32 + (tx >> 3)) * 2);
			int px = e & 0x400 ? 7 - (tx & 7) : tx & 7;
			int py = e & 0x800 ? 7 - (ty & 7) : ty & 7;
			uint32_t a = charBase + (e & 0x3FF) * 64 + py * 8 + px;
			int idx = a < 0x10000 ? vram[a] : 0;
			uint16_t c = idx ? _to5551(pal[idx]) : 0;
			if (mmIsGs2 && y >= 110) {
				c = 0; // La Edad Perdida's copyright line, below the logo on BG2 too
			}
			if (mmLogoBuf[y * MM_WORLD_TEX + x] != c) {
				mmLogoBuf[y * MM_WORLD_TEX + x] = c;
				changed = true;
			}
		}
	}
	if (!changed) {
		return;
	}
	_logoUpload();
	mmLogoHave = true;
	FILE* f = fopen(mmLogoFile, "wb");
	if (f) {
		uint32_t magic = MM_LOGO_MAGIC;
		fwrite(&magic, sizeof(magic), 1, f);
		for (y = 0; y < MM_WORLD_H; ++y) {
			fwrite(&mmLogoBuf[y * MM_WORLD_TEX], sizeof(uint16_t), MM_WORLD_W, f);
		}
		fclose(f);
	}
}

// The mountain's base under the title screen. The intro climbs the mountain
// (mode 0, DISPCNT 0xF740: the mountain on BG2, BG2CNT 0x1E81, sky on BG1,
// BG2's VOFS going down as the camera rises); the title then shows its peak.
// While the climb is still at the base (BG2 VOFS 64-255), every 4th frame
// as shown (without its sprites when they float in 3D) is a candidate and
// the brightest one (it fades in) is kept, then saved to SD when the climb
// ends. On the title screen (mode 0, BG2 alone at BG2CNT 0x0681, map ID 0)
// it fills the bottom screen.
#define MM_MT_FILE "sdmc:/3ds/mgba/gs_mtbase.bin"
// Version 2: the picture, then a byte per pixel, 1 where BG2 (the mountain)
// drew it. Version 1 files ("GSMT", no mask) are ignored: the next intro
// that isn't skipped captures it again.
#define MM_MT_MAGIC 0x324D5347 // "GSM2"
#define MM_OUT_STRIDE 512

static C3D_Tex mmMtTex;
static uint16_t* mmMtBuf = NULL;
static uint8_t mmMtMask[MM_WORLD_W * MM_WORLD_H];
static bool mmMtOk = false;
static bool mmMtHave = false;
static int mmMtFrames = 0;
static uint32_t mmMtBest = 0;
// Its Scale2x copy (480x320), drawn with bilinear filtering: at 2.16x the
// picture's own pixels came out 2 or 3 wide (steps), plain filtering blurred
// it, and Scale2x first keeps the edges while the filter only evens out the
// last 8%.
static C3D_Tex mmMt2xTex;
static uint16_t* mmMt2xBuf = NULL;
static bool mmMt2xOk = false;

// What is shown, made from the capture so it matches the title above: the
// climb's mountain is painted lighter and bluer than the title's spire
// (average 172,157,179 against 156,133,138), so its pixels are scaled by
// those ratios; the sky is close already, but its clouds are dithered, so
// the sky is averaged over its 3x3 sky neighbours.
static uint16_t mmMtShow[MM_WORLD_W * MM_WORLD_H];

static void _mtPrepare(void) {
	static const int gain[3] = { 233, 218, 197 }; // R, G, B (/256)
	int x, y;
	for (y = 0; y < MM_WORLD_H; ++y) {
		for (x = 0; x < MM_WORLD_W; ++x) {
			uint16_t c = mmMtBuf[y * MM_WORLD_TEX + x];
			int r = c >> 11, g = (c >> 6) & 0x1F, b = (c >> 1) & 0x1F;
			if (mmMtMask[y * MM_WORLD_W + x]) {
				r = (r * gain[0] + 128) >> 8;
				g = (g * gain[1] + 128) >> 8;
				b = (b * gain[2] + 128) >> 8;
			} else {
				int sr = 0, sg = 0, sb = 0, n = 0;
				int dx, dy;
				for (dy = -1; dy <= 1; ++dy) {
					int yy = y + dy;
					if (yy < 0 || yy >= MM_WORLD_H) {
						continue;
					}
					for (dx = -1; dx <= 1; ++dx) {
						int xx = x + dx;
						if (xx < 0 || xx >= MM_WORLD_W || mmMtMask[yy * MM_WORLD_W + xx]) {
							continue;
						}
						uint16_t s = mmMtBuf[yy * MM_WORLD_TEX + xx];
						sr += s >> 11;
						sg += (s >> 6) & 0x1F;
						sb += (s >> 1) & 0x1F;
						++n;
					}
				}
				r = (sr + n / 2) / n;
				g = (sg + n / 2) / n;
				b = (sb + n / 2) / n;
			}
			mmMtShow[y * MM_WORLD_W + x] = (uint16_t) ((r << 11) | (g << 6) | (b << 1) | 1);
		}
	}
}

static void _mtUpload(void) {
	if (!mmMt2xOk) {
		// No room for the 2x copy: the capture as it is (mmMtBuf is also
		// what gets saved, so it stays untouched).
		_texUpload(&mmMtTex, mmMtBuf, MM_WORLD_TEX, MM_WORLD_TEX);
		return;
	}
	_mtPrepare();
	int x, y;
	for (y = 0; y < MM_WORLD_H; ++y) {
		const uint16_t* row = &mmMtShow[y * MM_WORLD_W];
		const uint16_t* up = y > 0 ? row - MM_WORLD_W : row;
		const uint16_t* down = y < MM_WORLD_H - 1 ? row + MM_WORLD_W : row;
		uint16_t* o0 = &mmMt2xBuf[(y * 2) * MM_WORLD_TEX * 2];
		uint16_t* o1 = o0 + MM_WORLD_TEX * 2;
		for (x = 0; x < MM_WORLD_W; ++x) {
			uint16_t p = row[x];
			uint16_t a = up[x];
			uint16_t d = down[x];
			uint16_t c = x > 0 ? row[x - 1] : p;
			uint16_t b = x < MM_WORLD_W - 1 ? row[x + 1] : p;
			o0[x * 2] = c == a && c != d && a != b ? a : p;
			o0[x * 2 + 1] = a == b && a != c && b != d ? b : p;
			o1[x * 2] = d == c && d != b && c != a ? c : p;
			o1[x * 2 + 1] = b == d && b != a && d != c ? d : p;
		}
	}
	_texUpload(&mmMt2xTex, mmMt2xBuf, MM_WORLD_TEX * 2, MM_WORLD_TEX * 2);
}

static void _mtInit(void) {
	mmMtOk = _texInit(&mmMtTex, &mmMtBuf, MM_WORLD_TEX, MM_WORLD_TEX);
	if (!mmMtOk) {
		return;
	}
	C3D_TexSetFilter(&mmMtTex, GPU_NEAREST, GPU_NEAREST);
	mmMt2xOk = _texInit(&mmMt2xTex, &mmMt2xBuf, MM_WORLD_TEX * 2, MM_WORLD_TEX * 2);
	FILE* f = fopen(MM_MT_FILE, "rb");
	if (!f) {
		return;
	}
	uint32_t magic = 0;
	bool ok = fread(&magic, sizeof(magic), 1, f) == 1 && magic == MM_MT_MAGIC;
	int y;
	for (y = 0; ok && y < MM_WORLD_H; ++y) {
		ok = fread(&mmMtBuf[y * MM_WORLD_TEX], sizeof(uint16_t), MM_WORLD_W, f) == MM_WORLD_W;
	}
	ok = ok && fread(mmMtMask, 1, sizeof(mmMtMask), f) == sizeof(mmMtMask);
	fclose(f);
	if (ok) {
		_mtUpload();
		mmMtHave = true;
	}
}

static void _mtCapture(struct GBA* gba) {
	const uint16_t* io = gba->memory.io;
	bool climb = io[0] == 0xF740 && io[6] == 0x1E81;
	// Taken once: the intro is always the same, and with 3D off its frames
	// hold the floating rings (sprites), which a later capture would keep.
	if (mmMtHave && !mmMtBest) {
		return;
	}
	if (!mmMtOk || !climb) {
		if (mmMtBest) {
			_mtUpload();
			mmMtHave = true;
			FILE* f = fopen(MM_MT_FILE, "wb");
			if (f) {
				uint32_t magic = MM_MT_MAGIC;
				fwrite(&magic, sizeof(magic), 1, f);
				int y;
				for (y = 0; y < MM_WORLD_H; ++y) {
					fwrite(&mmMtBuf[y * MM_WORLD_TEX], sizeof(uint16_t), MM_WORLD_W, f);
				}
				fwrite(mmMtMask, 1, sizeof(mmMtMask), f);
				fclose(f);
			}
		}
		mmMtBest = 0;
		mmMtFrames = 0;
		return;
	}
	int vofs = io[0x1A >> 1] & 0x1FF;
	if ((++mmMtFrames & 3) || vofs < 64 || vofs > 255) {
		return;
	}
	const uint16_t* frame = gsDisplay[gsFramesRendered & 1].frame;
	if (!frame) {
		return;
	}
	uint32_t sum = 1;
	int x, y;
	for (y = 0; y < MM_WORLD_H; y += 4) {
		for (x = 0; x < MM_WORLD_W; x += 4) {
			uint16_t c = frame[y * MM_OUT_STRIDE + x];
			sum += (c >> 11) + ((c >> 6) & 0x1F) + (c & 0x1F);
		}
	}
	if (sum <= mmMtBest) {
		return;
	}
	mmMtBest = sum;
	// Which pixels BG2 (8bpp, 256x256) covers now (the frame shown is at
	// most one behind; the climb moves a third of a line a frame).
	const uint8_t* vram = (const uint8_t*) gba->video.vram;
	uint32_t screenBase = ((io[6] >> 8) & 0x1F) * 0x800;
	uint32_t charBase = ((io[6] >> 2) & 3) * 0x4000;
	int hofs = io[0x18 >> 1] & 0x1FF;
	for (y = 0; y < MM_WORLD_H; ++y) {
		int ty = (y + vofs) & 0xFF;
		for (x = 0; x < MM_WORLD_W; ++x) {
			int tx = (x + hofs) & 0xFF;
			uint16_t e = _rd16(vram, screenBase + ((ty >> 3) * 32 + (tx >> 3)) * 2);
			int px = e & 0x400 ? 7 - (tx & 7) : tx & 7;
			int py = e & 0x800 ? 7 - (ty & 7) : ty & 7;
			uint32_t a = charBase + (e & 0x3FF) * 64 + py * 8 + px;
			mmMtMask[y * MM_WORLD_W + x] = a < 0x10000 && vram[a];
			uint16_t c = frame[y * MM_OUT_STRIDE + x];
			mmMtBuf[y * MM_WORLD_TEX + x] = (uint16_t) ((c & 0xF800) | (c & 0x07C0) | ((c & 0x1F) << 1) | 1);
		}
	}
}

// Golden Sun (Spain)'s title, also by its picture (gs-title.h): the boot's
// Nintendo screen has the same BG setup, and after a reset VRAM still holds
// the title's picture under it. How far the title has faded, as the share k
// of its fully shown palette the current one has, toward black (below 1) or
// white (above); -1 when the palette isn't the title's scaled that way (off
// by over 15%: the Nintendo screen's own palette). That palette is copied
// from the game the first time it is seen (known by its hash, gs-title.h).
static uint16_t mmTitlePal[256];
static bool mmTitlePalHave;

static float _mtTitleFade(const uint16_t* pal) {
	int ref = 0, sum = 0;
	int i, c;
	if (!mmTitlePalHave) {
		uint32_t h = 2166136261u;
		for (i = 0; i < 256; ++i) {
			h = (h ^ pal[i]) * 16777619u;
		}
		if (h != GS_TITLE_PAL_HASH && h != GS_TITLE_PAL_HASH_EN) {
			return -1;
		}
		memcpy(mmTitlePal, pal, sizeof(mmTitlePal));
		mmTitlePalHave = true;
	}
	const uint16_t* gsTitlePalette = mmTitlePal;
	for (i = 1; i < 256; ++i) {
		for (c = 0; c < 15; c += 5) {
			ref += (gsTitlePalette[i] >> c) & 0x1F;
			sum += (pal[i] >> c) & 0x1F;
		}
	}
	int full = 255 * 3 * 31;
	float k = sum <= ref ? (float) sum / ref : 1 + (float) (sum - ref) / (full - ref);
	float err = 0;
	for (i = 1; i < 256; ++i) {
		for (c = 0; c < 15; c += 5) {
			int r = (gsTitlePalette[i] >> c) & 0x1F;
			float want = k <= 1 ? r * k : r + (31 - r) * (k - 1);
			float d = ((pal[i] >> c) & 0x1F) - want;
			err += d < 0 ? -d : d;
		}
	}
	return err > 0.15f * (sum > ref ? sum : ref) ? -1 : k;
}

static void _mtDraw(struct GBA* gba, C3D_RenderTarget* target) {
	const uint16_t* io = gba->memory.io;
	bool title = (io[0] & 0x0407) == 0x0400 && io[6] == 0x0681 && !(io[0x18 >> 1] & 0x1FF) &&
	             !(io[0x1A >> 1] & 0x1FF) && _rd16((const uint8_t*) gba->memory.wram, 0x408) == 0;
	if (!mmMtHave || !title) {
		return;
	}
	const uint16_t* map = (const uint16_t*) ((const uint8_t*) gba->video.vram + 0x3000);
	uint32_t h = 2166136261u;
	int i;
	for (i = 0; i < 32 * 20; ++i) {
		h = (h ^ map[i]) * 16777619u;
	}
	if (h != GS_TITLE_MAP_HASH) {
		return;
	}
	// The title fades in and out through its palette (and may use the
	// brightness effect): the picture is dimmed or whitened to match, so it
	// fades along with the top screen.
	float k = _mtTitleFade(gba->video.palette);
	if (k < 0) {
		return;
	}
	float dim = k < 1 ? k : 1.0f;
	float white = k > 1 ? k - 1 : 0.0f;
	uint16_t bldcnt = io[0x50 >> 1];
	int bldy = io[0x54 >> 1] & 0x1F;
	if (bldy > 16) {
		bldy = 16;
	}
	if (bldcnt & 4) { // BG2 a first target
		if (((bldcnt >> 6) & 3) == 3) {
			dim *= (16 - bldy) / 16.0f;
		} else if (((bldcnt >> 6) & 3) == 2) {
			white += (1 - white) * bldy / 16.0f;
		}
	}
	if (dim < 0.02f) {
		return;
	}
	uint32_t g = (uint32_t) (dim * 255 + 0.5f);
	uint32_t color = 0xFF000000 | (g << 16) | (g << 8) | g;
	// 2.18x, so it goes on from the title's spire: that ends ~55 px wide on
	// the top screen, ~19 px right of its middle (the screens are centered
	// on each other), which the climb's mountain is at its line ~50 around x
	// 129. Lines 50-160 fill the screen (all of it) down to the base, columns
	// 47-193 put that spot under it (tuned by eye with the user).
	C3D_FrameDrawOn(target);
	ctrSetViewportSize(320, 240, true);
	if (mmMt2xOk) {
		ctrActivateTexture(&mmMt2xTex);
		ctrAddRectEx(color, 0, 0, 320, 240, 94, 100, 292, 220, 0);
	} else {
		ctrActivateTexture(&mmMtTex);
		ctrAddRectEx(color, 0, 0, 320, 240, 47, 50, 146, 110, 0);
	}
	if (white > 0.02f) {
		// The world picture's white corner, at that opacity.
		uint32_t a = (uint32_t) ((white > 1 ? 1 : white) * 255 + 0.5f);
		int t = MM_WTEX - 4;
		ctrActivateTexture(&mmWorldTex);
		ctrAddRectEx((a << 24) | 0xFFFFFF, 0, 0, 320, 240, t, t, 4, 4, 0);
	}
	ctrFlushBatch();
}

// Where the GBA screen sits on the bottom one (as the moved windows), so the
// logo lands between a battle's HUD and its panel.
static void _logoDraw(C3D_RenderTarget* target) {
	if (!mmLogoHave) {
		return;
	}
	C3D_FrameDrawOn(target);
	ctrSetViewportSize(320, 240, true);
	ctrActivateTexture(&mmLogoTex);
	ctrAddRectEx(0xFFFFFFFF, 0, 13, 320, 213, 0, 0, MM_WORLD_W, MM_WORLD_H, 0);
	ctrFlushBatch();
}

// Called once per frame after the game is drawn; draws onto `target` (the
// 320x240 bottom screen): the local area (mode 0) or the world map (mode 2)
// in Golden Sun, the logo in battle and while a map is being built.
static void _minimapDraw(struct mCore* core, C3D_RenderTarget* target) {
	if (!mmOk || !mmIsGoldenSun) {
		return;
	}
	struct GBA* gba = core->board;
	const uint8_t* ew = (const uint8_t*) gba->memory.wram;
	uint16_t dispcnt = gba->memory.io[0];
	// Input is scanned more than once per frame, so hidKeysDown() can miss
	// the press: compare with the last frame instead.
	static bool touching;
	bool touch = hidKeysHeld() & KEY_TOUCH;
	if (touch && !touching) {
		// Not on the random battles label (main.c).
		extern bool gsEncButtonContains(int x, int y);
		touchPosition pos;
		hidTouchRead(&pos);
		if (!gsEncButtonContains(pos.px, pos.py)) {
			mmZoom = !mmZoom;
		}
	}
	touching = touch;

	if (mmWorldOk) {
		// Walking the world map is mode 2; its field menu switches to mode 0
		// over a still of it, with the map ID still 2 (the world).
		bool walking = (dispcnt & 7) == 2 && !(dispcnt & 0x80);
		bool fieldMenu = (dispcnt & 7) == 0 && !(dispcnt & 0x80) && _rd16(ew, mmAMap) == 2 && !_worldMenu(gba);
		if (walking || fieldMenu) {
			mmWorldSince = 0;
			mmWorldMenuFrames = 0;
			mmStable = 0;
			if (walking) {
				_worldGrabPlayer(gba);
			}
			if (mmWorldHave) {
				_worldDraw(gba, target);
			} else {
				_logoDraw(target); // its map screen not seen yet
			}
			return;
		}
		if (mmWorldSince < 0x10000) {
			++mmWorldSince;
		}
		if (_worldMenu(gba)) {
			// Copied once it has settled (it fades in); La Edad Perdida's every
			// few frames while it scrolls.
			++mmWorldMenuFrames;
			if (mmWorldMenuFrames == 30 || (mmIsGs2 && mmWorldMenuFrames > 30 && !(mmWorldMenuFrames & 3))) {
				_worldCapture(gba);
			}
#ifdef GS_PERF_LOG
			// The game's white dot vs his world position, to fit the mapping.
			if (mmWorldMenuFrames >= 30 && mmWorldMenuFrames <= 90 && mmWorldMenuFrames % 20 == 10) {
				FILE* lf = fopen("sdmc:/3ds/mgba/minimap.log", "a");
				if (lf) {
					const uint16_t* oam = gba->video.oam.raw;
					fprintf(lf, "wm dot X=%d Z=%d:", _rd32(ew, 0x30CCC) >> 16, _rd32(ew, 0x30CD4) >> 16);
					int k;
					for (k = 0; k < 128; ++k) {
						int t = oam[k * 4 + 2] & 0x3FF;
						if ((t == 0x104 || t == 0x107) && (oam[k * 4] & 0x300) != 0x200) {
							fprintf(lf, " t%X@%d,%d", t, oam[k * 4 + 1] & 0x1FF, oam[k * 4] & 0xFF);
						}
					}
					fprintf(lf, "\n");
					fclose(lf);
				}
			}
#endif
			mmStable = 0;
			return;
		}
		mmWorldMenuFrames = 0;
		if (mmWorldDirty) {
			mmWorldDirty = false;
			_worldSave();
		}
	}

	// Local areas are drawn in mode 0; battles are mode 1.
	bool local = (dispcnt & 7) == 0 && !(dispcnt & 0x80);
	int w = _rd32(ew, mmACam + 0x10) >> 16;
	int h = _rd32(ew, mmACam + 0x14) >> 16;
	uint32_t sig = _rd16(ew, mmAMap) | ((uint32_t) (w & 0xFFF) << 10) | ((uint32_t) (h & 0x3FF) << 22);
	_logoCapture(gba);
	if (!mmIsGs2) {
		_mtCapture(gba);
		_mtDraw(gba, target);
	}
	if ((dispcnt & 7) == 1 && !(dispcnt & 0x80)) {
		_logoDraw(target);
	}
	// Map ID 1 is the start menu, not an area (its leftovers drew stripes).
	if (!local || _rd16(ew, mmAMap) <= 1 || (mmIsGs2 && _rd16(ew, mmAMap) == 2) || w < 16 || h < 16 || w > 2048 || h > 2048) {
		mmStable = 0;
		return;
	}
	if (sig != mmSig) {
		mmSig = sig;
		mmStable = 0;
		mmReady = false;
		mmLabelsOk = false;
		mmRoom = 0;
		mmRow = -1;
		// The player's picture is kept: he looks the same in the next area.
		memset(mmActor, 0, sizeof(mmActor));
		return;
	}
	// The field menu's pages reuse the area's VRAM and palettes: the area's
	// analysis and the picture being made wait while it's up and half a
	// second after (its tiles come back), then go on from where they were.
	// (Opened while a new area's map was being made, it drew garbage.)
	static int menuHold;
	if (mmAMenu && ew[mmAMenu]) {
		menuHold = 30;
	} else if (menuHold > 0) {
		--menuHold;
	}
	bool held = menuHold > 0;
	// Counts to one past MM_REFRESH_FRAMES, so each step fires once.
	bool stepped = false;
	if (!held && mmStable <= MM_REFRESH_FRAMES) {
		++mmStable;
		stepped = true;
	}
	int camX = _rd32(ew, mmACam) >> 16;
	int camY = _rd32(ew, mmACam + 4) >> 16;
	int slot = _findPlayer(gba, camX, camY, mmPlayerSlot);
	if (slot != mmPlayerSlot) {
		mmPlayerSlot = slot;
		memset(&mmPlayer, 0, sizeof(mmPlayer));
	}
	int playerX = _rd32(ew, mmAActors + slot * mmAActorStep + 4) >> 16;
	int playerY = _actorY(ew, slot);
	// Sprites only once the fade-in is over, so their colors are right.
	if (mmStable > MM_REFRESH_FRAMES) {
		if (mmSprOk && mmSpriteMode != MM_SPRITES_NONE) {
#ifdef GS_PERF_LOG
			u64 tc = svcGetSystemTick();
#endif
			_captureSprites(gba, camX, camY);
#ifdef GS_PERF_LOG
			tc = svcGetSystemTick() - tc;
			if (tc > mmProfCapture) {
				mmProfCapture = tc;
			}
#endif
		}
		static int playerFrames;
		uint32_t obj = _actorSprite(ew, slot);
		if (mmPlOk && obj && ++playerFrames >= 4) {
			playerFrames = 0;
			if (_grabSprite(gba, obj, playerX, playerY, camX, camY, mmPlBuf, MM_CELL, &mmPlayer) == 2) {
				_texUpload(&mmPlTex, mmPlBuf, MM_CELL, MM_CELL);
			}
		}
		// Facing the camera (actor +2, angle: 0x4000 down, 0xC000 up, 0x8000
		// left, 0 right), and standing still, for long enough that the last
		// grab shows it: copied for the world map every 16 frames of that.
		// Walking that way or diagonally, or any pose, only until there's a
		// better one.
		static int frontFrames, stillFrames;
		static int32_t lastX, lastZ;
		int angle = _rd16(ew, mmAActors + slot * mmAActorStep + 2);
		int32_t rawX = _rd32(ew, mmAActors + slot * mmAActorStep + 4);
		int32_t rawZ = _rd32(ew, mmAActors + slot * mmAActorStep + 0xC);
		frontFrames = angle >= 0x2000 && angle <= 0x6000 ? frontFrames + 1 : 0;
		stillFrames = rawX == lastX && rawZ == lastZ ? stillFrames + 1 : 0;
		lastX = rawX;
		lastZ = rawZ;
		bool straight = angle >= 0x3800 && angle <= 0x4800;
		int level = frontFrames < 8 ? 1 : stillFrames < 8 || !straight ? 2 : 3;
		bool due = level == 1 ? mmPlWorldLevel == 0 : (frontFrames & 15) == 8;
		if (mmPlWOk && mmPlayer.captured && due && level >= mmPlWorldLevel && _brightest(mmPlBuf) >= 24) {
			if (memcmp(mmPlWBuf, mmPlBuf, MM_CELL * MM_CELL * sizeof(uint16_t))) {
				memcpy(mmPlWBuf, mmPlBuf, MM_CELL * MM_CELL * sizeof(uint16_t));
				_texUpload(&mmPlWTex, mmPlWBuf, MM_CELL, MM_CELL);
			}
			mmPlWorld = mmPlayer;
			mmPlWorldLevel = level;
		}
	}
#ifdef GS_PERF_LOG
	// With sdmc:/3ds/mgba/mmdump.on, one snapshot during the fade-in (the
	// periodic ones are taken in gsMinimapDraw, in any mode).
	if (mmLiveDump && mmStable == 8) {
		_dump(gba, "sdmc:/3ds/mgba/minimap_fade.bin");
	}
	static u64 renderTicks, analyzeTicks, sliceMax;
	u64 t0 = svcGetSystemTick();
#endif
	// Rooms are found as soon as the area's tiles are in, then once more
	// after the fade-in, whose darkened palette the first pass caught.
	bool analyzed = false;
	if (stepped && (mmStable == MM_STABLE_FRAMES || mmStable == MM_REFRESH_FRAMES)) {
		mmW = w;
		mmH = h;
		_setup(gba);
		_findRooms();
		mmLabelsOk = true;
		analyzed = true;
#ifdef GS_PERF_LOG
		analyzeTicks = svcGetSystemTick() - t0;
#endif
	}
	if (!mmLabelsOk) {
		_logoDraw(target);
		return;
	}
	// A room entered within the area (a door inside an interior) gets the
	// same treatment: drawn once the fade settles, and again later.
	bool render = analyzed;
	int room = _roomAt(playerX, playerY);
	// New camera bounds (another part of a multi-room area) count as a new
	// room as well.
	int boundX0 = _rd32(ew, mmACam + 8) >> 16;
	int boundY0 = _rd32(ew, mmACam + 0xC) >> 16;
	bool boundsMoved = boundX0 != mmBoundX0 || boundY0 != mmBoundY0 || w != mmBoundX1 || h != mmBoundY1;
	mmBoundX0 = boundX0;
	mmBoundY0 = boundY0;
	mmBoundX1 = w;
	mmBoundY1 = h;
	if (boundsMoved && room && room == mmRoom) {
		mmRoom = 0;
	}
	if (held) {
		// (Nothing new while the menu is up: see menuHold.)
	} else if (room && room != mmRoom) {
		mmRoom = room;
		mmRoomAge = analyzed ? MM_STABLE_FRAMES : 0;
		mmReady = false;
		mmRow = -1;
	} else if (mmRoomAge < MM_REFRESH_FRAMES) {
		++mmRoomAge;
		render |= mmRoomAge == MM_STABLE_FRAMES || mmRoomAge == MM_REFRESH_FRAMES;
	}
	if (mmRoom && render) {
		_renderBegin(gba);
#ifdef GS_PERF_LOG
		renderTicks = 0;
		sliceMax = 0;
#endif
	}
	// Not on the frame that analyzed the area: that one has had its share.
	if (mmRow >= 0 && !analyzed && !held) {
#ifdef GS_PERF_LOG
		u64 t1 = svcGetSystemTick();
#endif
		bool done = _renderRows();
#ifdef GS_PERF_LOG
		u64 slice = svcGetSystemTick() - t1;
		renderTicks += slice;
		if (slice > sliceMax) {
			sliceMax = slice;
		}
		if (done) {
			gsMinimapFlushLog();
			FILE* f = fopen("sdmc:/3ds/mgba/minimap.log", "a");
			if (f) {
				fprintf(f, "built map=%u size=%dx%d bounds=%d,%d-%d,%d rooms=%d room=%d crop=%d,%d %dx%d step=%d glow=%x analyze=%.2fms render=%.2fms (max %.2fms/frame)\n",
				        _rd16(ew, 0x408), mmW, mmH, mmBoundX0, mmBoundY0, mmBoundX1, mmBoundY1, mmLabels, mmRoom, mmCropX, mmCropY, mmTw * mmStep, mmTh * mmStep,
				        mmStep, mmBlendTop, analyzeTicks / (double) CPU_TICKS_PER_MSEC,
				        renderTicks / (double) CPU_TICKS_PER_MSEC, sliceMax / (double) CPU_TICKS_PER_MSEC);
				int l;
				for (l = 0; l < mmLayers; ++l) {
					if (mmLayer[l].rx != 0x10000 || mmLayer[l].ry != 0x10000) {
						fprintf(f, "  parallax BG%d rate %08X,%08X cam %d,%d (area cam %d,%d)\n", mmLayer[l].bg,
						        (unsigned) mmLayer[l].rx, (unsigned) mmLayer[l].ry, mmLayer[l].lx, mmLayer[l].ly, mmCamX,
						        mmCamY);
					}
				}
				fclose(f);
			}
			// The picture itself (RGBA5551, mmTexSize square), to check new areas.
			char path[64];
			snprintf(path, sizeof(path), "sdmc:/3ds/mgba/minimap_%u_%d.raw", _rd16(ew, mmAMap), mmRoom);
			f = fopen(path, "wb");
			if (f) {
				fwrite(mmBuf, sizeof(uint16_t), mmTexSize * mmTexSize, f);
				fclose(f);
			}
			// And what it was made from.
			snprintf(path, sizeof(path), "sdmc:/3ds/mgba/minimap_%u_%d.bin", _rd16(ew, mmAMap), mmRoom);
			_dump(gba, path);
			// Clean builds don't write any of this: keep it out of the cost.
			mmLogTicks += svcGetSystemTick() - t1 - slice;
		}
#endif
		if (done) {
			mmReady = true;
		}
	}
	if (!mmReady) {
		_logoDraw(target);
		return;
	}

	// Screen pixels per texel: the whole room fits, or, zoomed, a fixed
	// density centered on the player (never smaller than fitting).
	float scale = 320.0f / mmShowW;
	if (240.0f / mmShowH < scale) {
		scale = 240.0f / mmShowH;
	}
	if (mmZoom && mmShowStep / MM_ZOOM_DENSITY > scale) {
		scale = mmShowStep / MM_ZOOM_DENSITY;
	}
	float f = scale / mmShowStep;
	float dw = mmShowW * scale;
	float dh = mmShowH * scale;
	float dx = (320 - dw) / 2;
	float dy = (240 - dh) / 2;
	if (dw > 320) {
		dx = 160 - (playerX - mmShowX) * f;
		dx = dx > 0 ? 0 : dx < 320 - dw ? 320 - dw : dx;
	}
	if (dh > 240) {
		dy = 120 - (playerY - mmShowY) * f;
		dy = dy > 0 ? 0 : dy < 240 - dh ? 240 - dh : dy;
	}

	C3D_FrameDrawOn(target);
	ctrSetViewportSize(320, 240, true);
	ctrActivateTexture(&mmTex);
	ctrAddRectEx(0xFFFFFFFF, (int) dx, (int) dy, (int) dw, (int) dh, 0, 0, mmShowW, mmShowH, 0);
	if (mmSprOk && mmSpriteMode != MM_SPRITES_NONE) {
		_drawSprites(gba, dx, dy, f, camX, camY);
	}

	float px = dx + (playerX - mmShowX) * f;
	float py = dy + (playerY - mmShowY) * f;
	if (mmPlayer.captured) {
		// Hans himself, a little larger than the map's scale when that is
		// small, so he stays easy to spot.
		float pf = f > 0.6f ? f : 0.6f;
		ctrActivateTexture(&mmPlTex);
		ctrAddRectEx(0xFFFFFFFF, (int) (px + mmPlayer.dx * pf), (int) (py + mmPlayer.dy * pf),
		             (int) (mmPlayer.w * pf + 0.5f), (int) (mmPlayer.h * pf + 0.5f), 0, 0, mmPlayer.w, mmPlayer.h, 0);
	} else {
		// Until his sprite has been seen once: a small red dot with a black
		// outline (colors are ABGR).
		ctrActivateTexture(&mmTex);
		ctrAddRectEx(0xFF000000, (int) px - 3, (int) py - 3, 6, 6, mmMax, mmMax, 4, 4, 0);
		ctrAddRectEx(0xFF2020FF, (int) px - 2, (int) py - 2, 4, 4, mmMax, mmMax, 4, 4, 0);
	}
	ctrFlushBatch();
}

void gsMinimapDraw(struct mCore* core, C3D_RenderTarget* target) {
#ifdef GS_PERF_LOG
	// Cost of the minimap per frame (capture, analysis, rendering, drawing),
	// logged every 600 frames; and, with mmdump.on, a snapshot every 2 s in
	// any mode (battles, the world map and its menus too).
	static u64 total, worst;
	static int frames, liveFrames;
	// With mmdump.on, the intro's climb (DISPCNT 0xF740) every 4th frame too,
	// to minimap_climb_NNN.bin.
	if (mmLiveDump && mmIsGoldenSun) {
		static int climbFrames, climbDumps;
		struct GBA* cg = core->board;
		if (cg->memory.io[0] == 0xF740 && !(++climbFrames & 3) && climbDumps < 400) {
			char name[64];
			// The frame as shown (RGB565, 240x160), not VRAM: its layers
			// are rewritten as it goes.
			snprintf(name, sizeof(name), "sdmc:/3ds/mgba/minimap_climb_%03d.bin", climbDumps++);
			const uint16_t* shown = gsDisplay[gsFramesRendered & 1].frame;
			FILE* cf = shown ? fopen(name, "wb") : NULL;
			if (cf) {
				int cy;
				for (cy = 0; cy < MM_WORLD_H; ++cy) {
					fwrite(&shown[cy * MM_OUT_STRIDE], sizeof(uint16_t), MM_WORLD_W, cf);
				}
				fclose(cf);
			}
		}
	}
	if (mmLiveDump && mmIsGoldenSun && ++liveFrames >= 120) {
		liveFrames = 0;
		_dump(core->board, "sdmc:/3ds/mgba/minimap_live.bin");
	}
	u64 t0 = svcGetSystemTick();
#endif
	_minimapDraw(core, target);
#ifdef GS_PERF_LOG
	u64 t = svcGetSystemTick() - t0 - mmLogTicks;
	mmLogTicks = 0;
	total += t;
	if (t > worst) {
		worst = t;
	}
	if (++frames >= 600) {
		// Kept in memory: opening the SD here stalled the frame ~75 ms every
		// 10 s (battle_perf.log). Written with the next map line or on exit.
		if (sizeof(mmCostLog) - mmCostLogLen < 256) {
			gsMinimapFlushLog();
		}
		mmCostLogLen += snprintf(mmCostLog + mmCostLogLen, sizeof(mmCostLog) - mmCostLogLen,
		                         "cost over %d frames: avg %.3fms max %.3fms (uploads %.3fms total, max %.3fms; sprite pass max %.3fms)\n",
		                         frames, total / (double) CPU_TICKS_PER_MSEC / frames, worst / (double) CPU_TICKS_PER_MSEC,
		                         mmProfUploadSum / (double) CPU_TICKS_PER_MSEC, mmProfUpload / (double) CPU_TICKS_PER_MSEC,
		                         mmProfCapture / (double) CPU_TICKS_PER_MSEC);
		mmProfUpload = mmProfUploadSum = mmProfCapture = 0;
		total = 0;
		worst = 0;
		frames = 0;
	}
#endif
}
