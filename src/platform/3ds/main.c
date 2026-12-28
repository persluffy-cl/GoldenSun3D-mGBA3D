/* Copyright (c) 2013-2015 Jeffrey Pfau
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include <mgba/core/core.h>
#include <mgba/core/serialize.h>
#include <stdio.h>

#ifdef MGBA_PGO_GENERATE
// Embedded/newlib targets don't reliably run gcov's atexit-registered dump,
// so force it explicitly before the program exits.
extern void __gcov_dump(void);
#endif
// Writes the rolling per-frame cpu/render/draw timing history (see
// src/feature/gui/gui-runner.c) to sdmc:/3ds/mgba/perf_history.log. Single
// file write on clean exit, not per-frame.
extern void gsDumpHistory(void);
extern void gsDumpPcHistogram(void);
extern void gsShadowDump(void);
#ifdef M_CORE_GBA
#include <mgba/gba/interface.h>
#include <mgba/internal/gba/gba.h>
#include <mgba/internal/gba/input.h>
#include <mgba/internal/gba/renderers/video-software.h>
#endif
#ifdef M_CORE_GB
#include <mgba/internal/gb/gb.h>
#endif
#include "feature/gui/gui-runner.h"
#include <mgba-util/gui.h>
#include <mgba-util/gui/file-select.h>
#include <mgba-util/gui/font.h>
#include <mgba-util/gui/menu.h>
#include <mgba-util/math.h>
#include <mgba-util/memory.h>

#include <mgba-util/platform/3ds/3ds-vfs.h>
#include <mgba-util/threading.h>
#include "ctr-gpu.h"
#include "../../gba/gs_rom.h"
#include "gs-title.h"
#include "gs-mark3d.h"

#include <3ds.h>
#include <3ds/gpu/gx.h>

mLOG_DECLARE_CATEGORY(GUI_3DS);
mLOG_DEFINE_CATEGORY(GUI_3DS, "3DS", "gui.3ds");

// Wide view needs room for GBA_VIDEO_HORIZONTAL_PIXELS (240) + GBA_VIDEO_WIDE_MARGIN (120) = 360;
// textures/buffers are kept at a convenient power-of-two stride.
#define GBA_OUTPUT_STRIDE 512

static enum ScreenMode {
	SM_PA_BOTTOM,
	SM_AF_BOTTOM,
	SM_SF_BOTTOM,
	SM_PA_TOP,
	SM_AF_TOP,
	SM_SF_TOP,
	SM_MAX
} screenMode = SM_PA_TOP;

static enum FilterMode {
	FM_NEAREST,
	FM_LINEAR_1x,
	FM_LINEAR_2x,
	FM_LINEAR_3x,
	FM_MAX
} filterMode = FM_LINEAR_3x;

static enum DarkenMode {
	DM_NATIVE,
	DM_MULT,
	DM_MULT_SCALE,
	DM_MULT_SCALE_BIAS,
	DM_MAX
} darkenMode = DM_NATIVE;

#define _3DS_INPUT 0x3344534B

#ifdef GS_AUDIO_32K
// Half the samples at half the rate keeps each DSP buffer at ~19.5ms, so the
// cushion and rate control behave exactly as they did at 65536Hz.
#define AUDIO_SAMPLES 640
#else
#define AUDIO_SAMPLES 1280
#endif
#define AUDIO_SAMPLE_BUFFER (AUDIO_SAMPLES * 16)
// Bumped from 4 -- user report: audio sounds bad specifically during frames
// that aren't hitting a stable ~58-59fps, suggesting DSP buffer underrun
// (not an HLE formula bug -- those were separately found/fixed and verified
// 0 mismatches) when the emulator falls behind real-time for more than the
// old 4*1280-sample (~156ms @ 32728Hz) cushion. More buffers = more
// jitter-absorbing headroom at the cost of a little extra audio latency.
// Must stay a power of 2 (see _postAudioBuffer's "& (DSP_BUFFERS - 1)").
#define DSP_BUFFERS 8
// Buffers (~39ms each) the DSP queue is refilled to after running dry, and
// the depth dynamic rate control steers toward.
#define GS_AUDIO_CUSHION_BUFFERS 4
// Dynamic rate control: playback rate nudged by this fraction per buffer of
// queue depth away from the target, capped at +/- GS_AUDIO_DRC_MAX. Real
// hardware showed emulation producing ~0.5% faster than the DSP consumed,
// filling the queue until audio had to be dropped.
#define GS_AUDIO_DRC_GAIN 0.005f
#define GS_AUDIO_DRC_MAX 0.01f
// Configure > Slow audio (see _postAudioBuffer) and when audio last came in.
static int gsSlowAudio = 0;
static u64 gsAudioLastPost = 0;

static struct m3DSRotationSource {
	struct mRotationSource d;
	accelVector accel;
	angularRate gyro;
} rotation;

static struct m3DSImageSource {
	struct mImageSource d;
	Handle handles[2];
	u32 bufferSize;
	u32 transferSize;
	void* buffer;
	unsigned cam;
} camera;
// `cam:u` is left uninitialized until a game actually requests the camera
// peripheral (most GBA games, including Golden Sun, never do): holding an
// open camera session appears to make the New3DS's QTM (face-tracking /
// Super-Stable 3D) service back off, even with no camera actually active.
static bool camInitialized = false;

static enum {
	NO_SOUND,
	DSP_SUPPORTED
} hasSound;

// TODO: Move into context
static mColor* outputBuffer = NULL;
static mColor* screenshotBuffer = NULL;
static struct mAVStream stream;
static int16_t* audioLeft = NULL;
static size_t audioPos = 0;
static double fpsRatio;
static void _setAudioBaseRate(unsigned sampleRate);
// libctru has no getter for this; tracked so the speedup check can restore it.
static bool gsSpeedupRequested = false;
static C3D_Tex outputTexture[2];
static int activeOutputTexture = 0;
static C3D_Tex spriteTexture;
static uint16_t* spriteTexBuffer = NULL;
extern uint16_t* gsSpriteTexRows;
extern bool gsSpriteRowUsed[160];
static ndspWaveBuf dspBuffer[DSP_BUFFERS];
static int bufferId = 0;

// Writes a buffer the GPU/DSP will read back to memory with the kernel call
// instead of GSPGPU_/DSP_FlushDataCache: those are IPC requests to the
// gsp/dsp services, which can keep the emulation thread waiting.
static inline void _gsFlushForDevice(const void* data, u32 size) {
	svcFlushProcessDataCache(CUR_PROCESS_HANDLE, (u32) data, size);
}
static bool frameLimiter = true;
static u32 frameCounter;

static C3D_RenderTarget* topScreen;
static C3D_RenderTarget* topScreenRight;
static C3D_RenderTarget* bottomScreen;
static C3D_RenderTarget* gsCurrentEyeTarget = NULL;
static bool gsStereoEnabled = true;
// Golden Sun bottom-screen minimap (gs-minimap.c), config "gsMinimap".
static bool gsMinimapEnabled = true;
// The dialog box style chosen in the menu (masks for gsDialogHideMask /
// gsDialogBlendMask); applied frame by frame, to dialogs only.
static uint16_t gsDialogHideStyle = 0;
static uint16_t gsDialogBlendStyle = 0;
// Golden Sun windows on the bottom screen outside battle: 0 no, 1 dialogs
// (menus stay on top), 2 dialogs and menus, 3 menus (dialogs stay on top).
static int gsUiFieldStyle = 0;
// In battle: 0 no, 1 HUD and commands (messages stay on top), 2 all.
static int gsUiBattleStyle = 0;
static bool gsIsGoldenSun = false;
// The bottom screen labels in English for the English game (AGSE), else Spanish.
static bool gsUiEnglish = false;
// The windows-to-the-bottom-screen and dialog options work in Golden Sun and
// La Edad Perdida, from these EWRAM offsets: the field menu flag, the battle
// phase (2 choosing commands; 0: not known), the map ID, and BG1CNT of the
// map screen (R).
static struct {
	bool on;
	uint32_t menu, phase, mapId;
	uint16_t mapCnt;
} gsUiGame;

// Field leader (config gsLeaderSprite 1): the map sprite follows the party
// order (EWRAM 0x02000438, one character id per member, the leader first).
// The field sprite table in ROM has 0x14-byte entries (size, a count,
// frames, animations; 0 Isaac, 1-3 Garet, Ivan, Mia). Each sprite state
// (0x18 bytes, at the array whose address is at IWRAM 0x03001E5C: IWRAM
// 0x03002E00 in areas, EWRAM 0x020337A4 on the world map) holds u16 id,
// type 5 for the party, frames table, animation list, running script.
// Only the player's frames table is changed: the game's logic (stairs,
// scenes) waits on Isaac's own scripts, and changing the list or the id
// hung or crashed it there. Isaac's animations index his 210 frames; the
// table given instead maps each of those indices to the leader's frame
// for the same animation (the two lists matched animation by animation,
// in steps of 5 (a pose's 5 directions) or one by one after an F0 command,
// a pose's standing frame where nothing matches). The tables (3 x 210
// pointers) go in the zero-filled end of the loaded ROM.
// Isaac's single-frame poses the leader has no match for (stairs, ladders,
// scenes; frames 135 on) show the leader's back, one frame for all of them
// (each frame's own direction spun the sprite round), or with config value
// 2 Isaac himself.
static bool gsLeaderSprite = false;
static bool gsLeaderIsaacSpecial = false;
static bool gsLeaderOk = false;
// Perf builds: sdmc:/3ds/mgba/leader.on (a digit) forces that leader, to
// test without reordering the party.
static int gsLeaderForce = -1;
// The game's numbers: Golden Sun (the walker Isaac, 210 frames, 25
// animations) or La Edad Perdida (table 0x08300000, eight characters, the
// walker Felix with 204 frames, party at 0x02000458, the sprite states'
// pointer at IWRAM 0x0300000C; 0x02030F02 is 1 while the field menu is up;
// 0x02030186/0x0203015A looked like it but stay 1 once a menu was opened).
#define GS_LEADER_CHARS 8
#define GS_LEADER_FRAMES_MAX 256
struct GSLeaderGame {
	uint32_t table; // ROM offset of the field sprite table
	int chars; // its entries the party can have
	int base; // the walker's id
	uint32_t party; // EWRAM offset of the party order
	uint32_t states; // IWRAM offset of the sprite states' address
	uint32_t menu, menu2; // EWRAM offsets of the field menu flag (either one set)
	int frames; // the walker's frame count
	int anims; // animations every character's list has
	bool gs2;
};
static struct GSLeaderGame gsL;
static uint32_t gsLeaderTable[GS_LEADER_CHARS]; // GBA address of each leader's table
// The characters' own frames tables: an earlier build put them on Isaac's
// state, which states saved then still have.
static uint32_t gsLeaderOwn[GS_LEADER_CHARS];
static uint32_t gsLeaderOwnAnims[GS_LEADER_CHARS];
// How each character's frames are packed (entry +10, copied by the game to
// the sprite state's +7): 3 compressed, 0 raw (La Edad Perdida's Felix).
static uint8_t gsLeaderPacking[GS_LEADER_CHARS];

// The frame indices script `at` shows, in order (up to 16), and whether it
// is in single-frame mode (an F0 command first).
static int _gsLeaderScript(const uint8_t* rom, uint32_t romSize, uint32_t script, int* out, bool* single) {
	uint32_t at = script & 0x01FFFFFF;
	*single = false;
	if ((script >> 24) != 0x08 || at + 40 > romSize) {
		return 0;
	}
	const uint8_t* s = rom + at;
	int i = 0, n = 0;
	if (s[0] == 0xF0) {
		*single = true;
		i = 2;
	}
	for (; i < 38 && n < 16 && s[i] < 0xF0; i += 2) {
		out[n++] = s[i];
	}
	return n;
}

// Whether every frame of a normal script starts one of the leader's
// 5-direction poses.
static bool _gsLeaderPosed(const int* fk, int nk, const bool* lone, int count) {
	int j;
	for (j = 0; j < nk; ++j) {
		if (fk[j] + 4 >= count || lone[fk[j]]) {
			return false;
		}
	}
	return true;
}

// How the walker's frames go: a pose's direction (0 front to 4 back), -1 when
// shown on its own; and those shown from behind.
static int8_t gsLeaderDir[GS_LEADER_FRAMES_MAX];
static bool gsLeaderBack[GS_LEADER_FRAMES_MAX];

// Skins (La Edad Perdida): a character drawn as somebody else, in battle and
// walking; nothing else of him changes. In battle each character is a body
// sprite and one per kind of weapon (records 0x1EA-0x20D of the field table's
// list: 20 frames each, in pairs seen from the front and from behind, plain
// run-length data in ROM; 1-0xDF a colour, over it as many clear pixels, 0 the
// end). The enemies' sprites are the same kind of frames, compressed whole
// (listed at 0x2E91C as asset, sprite; assets at 0x680000), and have the same
// animations: still, idle, attack, Psynergy, ready, hurt. So the body's frames
// are given an enemy's, animation by animation, and the weapons' an empty one.
// Those who are only in the field are drawn twice as big there. It all goes in
// the zeros at the end of the loaded ROM.
#define GS_SKIN_RECORDS 0x300000
#define GS_SKIN_FIRST 0x1EA
#define GS_SKIN_LAST 0x20D
#define GS_SKIN_TABLES 0x08310884
#define GS_SKIN_FRAMES 20
#define GS_SKIN_PAIRS 0x2E91C
#define GS_SKIN_ASSETS 0x680000
#define GS_SKIN_COLOURS 0x203A8
#define GS_SKIN_SLOT 0x8800 // a character's: 20 pointers and the frames
#define GS_SKIN_FACES (GS_LEADER_CHARS * GS_SKIN_SLOT + 0x1000)
#define GS_SKIN_ROOM (GS_SKIN_FACES + 0xC000)
// The faces (dialogs, menus, the battle's commands): asset 0x1D6, a list of
// 16-bit offsets (0-6 and 8 the characters'; 7 is Alex), each to 16 colours and the 32x32
// pixels as places in a list where the last colour used goes first.
#define GS_FACES 0x1D6
#define GS_FACES_SIZE 0x8A00
#define GS_FACE_MAX 0x400
#define GS_FACE_OF(C) ((C) < 7 ? (C) : 8)
// (foe: the enemy whose name, level and attacks it has; 1 a set of ours.
// face: the dialogs' one; without one it is cut from the drawing, at its head.)
static const struct { const char* name; uint16_t battle; uint8_t colours; uint8_t field; uint16_t foe; uint8_t face, headX, headY; } gsSkins[] = {
	{ "sin disfraz", 0, 0, 0, 0 }, { "Alex", 0, 0, 0x39, 1, 23 }, { "Link", 0, 0, 0xDC, 0 }, { "Saturos", 0x279, 0, 0, 0x162, 21 },
	{ "Menardi", 0x27A, 0, 0, 0x164, 22 }, { "Karst", 0x238, 0, 0x17, 0x73, 67 }, { "Agatio", 0x23F, 0, 0x21, 0x70, 68 }, { "Briggs", 0x234, 0, 0, 0x50, 58 },
	{ "Moapa", 0x242, 0, 0, 0x6A, 54 }, { "Caballero", 0x241, 0, 0, 0x6C }, { "Star Magician", 0x220, 0, 0, 0xA4, 0, 13, 2 }, { "Azart", 0x280, 0, 0, 0x156 },
	{ "Asesino", 0x218, 3, 0, 0x98 }, { "Sentinel", 0x22A, 0, 0, 0 }, { "Valukar", 0x230, 0, 0, 0xD1, 0, 27, 2 }, { "Armadura", 0x223, 0, 0, 0xD4 },
	{ "Espectro", 0x221, 0, 0, 0xD7 }, { "Sirena", 0x25E, 0, 0, 0x119 }, { "Arpia", 0x24D, 0, 0, 0x116, 0, 26, 6 }, { "Minotauro", 0x226, 0, 0, 0xC5 },
	{ "Hombre lobo", 0x227, 1, 0, 0x93 }, { "Lagarto", 0x276, 0, 0, 0x14A }, { "Gargola", 0x256, 0, 0, 0x134, 0, 14, 6 }, { "Golem", 0x24E, 0, 0, 0x13A },
	{ "Esqueleto", 0x26F, 0, 0, 0xF8 }, { "Momia", 0x228, 0, 0, 0x8D }, { "Goblin", 0x225, 0, 0, 0x7B }, { "Quimera", 0x253, 0, 0, 0x143, 0, 30, 4 },
	{ "Cerbero", 0x25C, 0, 0, 0x13E, 0, 28, 14 }, { "Fenix", 0x222, 0, 0, 0xBC, 0, 30, 22 }, { "Dragon azul", 0x20E, 0, 0, 0xBF, 0, 32, 4 }, { "Bestia roja", 0x215, 0, 0, 0, 0, 30, 12 },
	{ "Hombre bestia", 0, 0, 0x2A, 0, 55 }, { "Raton", 0, 0, 0x16, 0 }, { "Sabio", 0, 0, 0x23, 0 }, { "Guerrero rojo", 0, 0, 0xEF, 0 },
	{ "Guardia", 0, 0, 0xE7, 0 }, { "Dama azul", 0, 0, 0x1F, 0 }, { "Bailarina", 0, 0, 0x3F, 0 }, { "Cocinero", 0, 0, 0xD4, 0 },
	{ "Marinero", 0, 0, 0xE0, 0 }, { "Minero", 0, 0, 0xD7, 0 }, { "Anciano", 0, 0, 0x38, 0 }, { "Enmascarado", 0, 0, 0x2E, 0 },
	{ "Turbante rojo", 0, 0, 0x1A, 0, 53 },
};
#define GS_SKINS ((int) (sizeof(gsSkins) / sizeof(*gsSkins)))
// Each one's body record; the weapons' follow it.
static const uint16_t gsSkinBody[GS_LEADER_CHARS + 1] = { 0x1EA, 0x1EF, 0x1F4, 0x1F8, 0x1FC, 0x201, 0x205, 0x209, 0x20E };
static struct mGUIRunner* gsSkinRunner;
static bool gsSkinOk = false;
static uint32_t gsSkinRoom;
static bool gsSkinFresh = false; // a ROM just loaded
static uint8_t gsSkin[GS_LEADER_CHARS]; // the ones in use
static int gsSkinMode = 1; // 0 only drawn, 1 with its attacks, 2 its level and stats too
static uint8_t gsSkinBuilt[GS_LEADER_CHARS]; // what each slot holds
static uint8_t gsSkinFieldBuilt = 0, gsSkinFieldPacking = 0;

static uint32_t _gsRom32(const uint8_t* rom, uint32_t at) {
	uint32_t v;
	memcpy(&v, rom + at, 4);
	return v;
}

static uint32_t _gsFormIn16(const uint8_t* at) {
	return at[0] | (at[1] << 8);
}

static void _gsFormOut16(uint8_t* at, uint32_t v) {
	at[0] = v;
	at[1] = v >> 8;
}

// The game's two compressions; the size, or 0.
static int _gsSkinUnpack(const uint8_t* in, const uint8_t* end, uint8_t* out, int max) {
	int n = 0, i;
	uint8_t type = *in++;
	if (type == 1) {
		while (in + 24 < end) {
			int flags = *in++;
			for (i = 0; i < 8; ++i, flags <<= 1) {
				if (!(flags & 0x80)) {
					if (n >= max) {
						return 0;
					}
					out[n++] = *in++;
					continue;
				}
				int back = (in[0] & 0xF0) << 4 | in[1], size = in[0] & 15;
				in += 2;
				if (!size) {
					if (!back) {
						return n;
					}
					size = *in++ + 16;
				}
				++size;
				if (!back || back > n || n + size > max) {
					return 0;
				}
				for (; size; --size, ++n) {
					out[n] = out[n - back];
				}
			}
		}
		return 0;
	}
	if (type) {
		return 0;
	}
	uint32_t buf = 0;
	int have = 0;
#define GS_BITS(N) ({ int b_ = (N); while (have < b_) { buf |= (uint32_t) (in < end ? *in : 0) << have; ++in; have += 8; } \
	uint32_t v_ = buf & ((1u << b_) - 1); buf >>= b_; have -= b_; (int) v_; })
	while (in < end) {
		if (GS_BITS(1)) {
			if (n >= max) {
				return 0;
			}
			out[n++] = GS_BITS(8);
			continue;
		}
		int size = 2;
		while (size < 6 && GS_BITS(1)) {
			++size;
		}
		if (size == 6) {
			if (!GS_BITS(1)) {
				size = 6 + GS_BITS(1);
			} else if ((i = GS_BITS(2))) {
				size = i + 7;
			} else if ((i = GS_BITS(7))) {
				size = i + 10;
			} else {
				return n;
			}
		}
		int back;
		if (GS_BITS(1)) {
			back = GS_BITS(5);
		} else {
			int w = n - 0x21, bits = 12;
			if (w >= 0 && w < 0x800) {
				for (bits = 0; w >> bits; ++bits) {
				}
			}
			back = GS_BITS(bits) + 0x20;
		}
		if (back >= n || n + size > max) {
			return 0;
		}
		for (; size; --size, ++n) {
			out[n] = out[n - 1 - back];
		}
	}
#undef GS_BITS
	return 0;
}

// A field sprite's frame at twice its size (64x64), `up` lines higher.
static int _gsSkinDouble(const uint8_t* rom, uint32_t at, bool header, int up, uint8_t* out) {
	static uint8_t px[32 * 32];
	memset(px, 0, sizeof(px));
	if (header) {
		at += 2;
	}
	int p = 0, x, y, n = 0, clear = 0;
	for (; p < 32 * 32 && rom[at]; ++at) {
		if (rom[at] > 0xDF) {
			p += rom[at] - 0xDF;
		} else {
			px[p++] = rom[at];
		}
	}
	for (y = up; y < 64 + up; ++y) {
		for (x = 0; x < 64; ++x) {
			uint8_t c = y < 64 ? px[(y >> 1) * 32 + (x >> 1)] : 0;
			if (!c) {
				++clear;
				continue;
			}
			for (; clear > 0; clear -= 32) {
				out[n++] = 0xDF + (clear > 32 ? 32 : clear);
			}
			clear = 0;
			out[n++] = c;
		}
	}
	for (; clear > 0; clear -= 32) {
		out[n++] = 0xDF + (clear > 32 ? 32 : clear);
	}
	out[n++] = 0;
	return n;
}

static bool _gsSkinBuild(struct GBA* gba, int c, int skin) {
	uint8_t* rom = (uint8_t*) gba->memory.rom;
	const uint32_t romSize = gba->memory.romSize;
	const uint32_t slot = gsSkinRoom + c * GS_SKIN_SLOT;
	uint8_t* data = rom + slot + GS_SKIN_FRAMES * 4;
	const int max = GS_SKIN_SLOT - GS_SKIN_FRAMES * 4;
	const uint32_t base = 0x08000000 + slot + GS_SKIN_FRAMES * 4;
	uint32_t table[GS_SKIN_FRAMES];
	int f, i;
	if (!gsSkins[skin].battle) {
		const uint32_t rec = GS_SKIN_RECORDS + gsSkins[skin].field * 0x14;
		const uint32_t frames = _gsRom32(rom, rec + 12) & 0x01FFFFFF;
		if (rom[rec] != 32 || rom[rec + 1] != 32 || frames + 20 > romSize) {
			return false;
		}
		uint32_t at[4];
		int n = 0;
		for (i = 0; i < 4; ++i) {
			// Front, back, and both a little higher (idle).
			uint32_t src = _gsRom32(rom, frames + (i & 1 ? rom[rec + 4] - 1 : 0) * 4) & 0x01FFFFFF;
			if (src + 0x500 > romSize) {
				return false;
			}
			at[i] = base + n;
			n += _gsSkinDouble(rom, src, rom[rec + 10] == 3, i & 2 ? 1 : 0, data + n);
		}
		for (f = 0; f < GS_SKIN_FRAMES; ++f) {
			table[f] = at[(f & 1) | (f == 2 || f == 3 || f >= 16 ? 2 : 0)];
		}
	} else {
		int asset = -1;
		for (i = 0; i < 0x100 && asset < 0; ++i) {
			uint32_t pair = _gsRom32(rom, GS_SKIN_PAIRS + i * 4);
			if (!(pair >> 16)) {
				break;
			}
			if (pair >> 16 == gsSkins[skin].battle) {
				asset = pair & 0xFFFF;
			}
		}
		if (asset < 0) {
			return false;
		}
		uint32_t src = _gsRom32(rom, GS_SKIN_ASSETS + asset * 4) & 0x01FFFFFF;
		int size = src < romSize ? _gsSkinUnpack(rom + src, rom + romSize, data, max) : 0;
		int count = 0, first = size;
		while (count < 32 && count * 4 + 4 <= size) {
			int at = _gsRom32(data, count * 4);
			if (at <= 0 || at >= size) {
				break;
			}
			if (at < first) {
				first = at;
			}
			++count;
		}
		if (count < 2) {
			return false;
		}
		if (gsSkins[skin].colours) {
			const uint8_t* to = rom + GS_SKIN_COLOURS + (gsSkins[skin].colours - 1) * 0x100;
			for (i = first; i < size; ++i) {
				if (data[i] <= 0xDF) {
					data[i] = to[data[i]];
				}
			}
		}
		int map[GS_SKIN_FRAMES];
		for (f = 0; f < GS_SKIN_FRAMES; ++f) {
			map[f] = -1;
		}
		const uint32_t mine = _gsRom32(rom, GS_SKIN_RECORDS + gsSkinBody[c] * 0x14 + 16) & 0x01FFFFFF;
		const uint32_t theirs = _gsRom32(rom, GS_SKIN_RECORDS + gsSkins[skin].battle * 0x14 + 16) & 0x01FFFFFF;
		int a, j, d;
		for (a = 0; a < 6; ++a) {
			int fi[16], fk[16];
			bool single;
			int ni = _gsLeaderScript(rom, romSize, _gsRom32(rom, mine + a * 4), fi, &single);
			int nk = _gsLeaderScript(rom, romSize, _gsRom32(rom, theirs + a * 4), fk, &single);
			for (j = 0; nk && j < ni; ++j) {
				for (d = 0; d < 2; ++d) {
					int to = fk[j < nk ? j : nk - 1] + d;
					if (fi[j] + d < GS_SKIN_FRAMES && map[fi[j] + d] < 0 && to < count) {
						map[fi[j] + d] = to;
					}
				}
			}
		}
		for (f = 0; f < GS_SKIN_FRAMES; ++f) {
			table[f] = base + _gsRom32(data, (map[f] < 0 ? f & 1 : map[f]) * 4);
		}
	}
	memcpy(rom + slot, table, sizeof(table));
	return true;
}

// The frames list for the walker's state.
static uint32_t _gsSkinField(struct GBA* gba, int id) {
	uint8_t* rom = (uint8_t*) gba->memory.rom;
	const uint32_t at = gsSkinRoom + GS_LEADER_CHARS * GS_SKIN_SLOT + 0x200;
	if (gsSkinFieldBuilt != id) {
		const uint32_t rec = GS_SKIN_RECORDS + id * 0x14;
		const int dirs = rom[rec + 4]; // front, side, back; or five
		const uint8_t* frames = rom + (_gsRom32(rom, rec + 12) & 0x01FFFFFF);
		static const uint8_t of3[5] = { 0, 0, 1, 1, 2 };
		const uint32_t list = _gsRom32(rom, rec + 16) & 0x01FFFFFF;
		const uint32_t mine = _gsRom32(rom, GS_SKIN_RECORDS + gsL.base * 0x14 + 16) & 0x01FFFFFF;
		int map[GS_LEADER_FRAMES_MAX], a, j, d, f;
		for (f = 0; f < gsL.frames; ++f) {
			d = gsLeaderDir[f] >= 0 ? gsLeaderDir[f] : gsLeaderBack[f] ? 4 : 0;
			map[f] = dirs == 5 ? d : of3[d];
		}
		// Walking and running, with its walk.
		int fk[16];
		bool single;
		int nk = _gsLeaderScript(rom, gba->memory.romSize, _gsRom32(rom, list + 2 * 4), fk, &single);
		for (a = 2; a <= 5 && nk && !single; a += 3) {
			int fi[16];
			bool lone;
			int ni = _gsLeaderScript(rom, gba->memory.romSize, _gsRom32(rom, mine + a * 4), fi, &lone);
			for (j = 0; j < ni && !lone; ++j) {
				for (d = 0; d < 5; ++d) {
					if (fi[j] + d < gsL.frames) {
						map[fi[j] + d] = fk[j % nk] + (dirs == 5 ? d : of3[d]);
					}
				}
			}
		}
		for (f = 0; f < gsL.frames; ++f) {
			memcpy(rom + at + f * 4, frames + map[f] * 4, 4);
		}
		gsSkinFieldBuilt = id;
		gsSkinFieldPacking = rom[rec + 10];
	}
	return 0x08000000 + at;
}

// A face cut from a skin's drawing, in the game's format; its size, or 0.
static int _gsSkinFace(struct GBA* gba, int c, int skin, uint8_t* out) {
	const uint8_t* rom = (const uint8_t*) gba->memory.rom;
	static const uint8_t start[8] = { 0x1F, 0, 0xDF, 1, 0xFF, 3, 0xE0, 3 };
	const uint8_t* colours = rom + (memcmp(rom + 0x17B14, start, 8) ? 0x17B3C : 0x17B10);
	if (memcmp(colours + 4, start, 8)) {
		return 0;
	}
	static uint8_t px[64 * 64];
	memset(px, 0, sizeof(px));
	uint32_t at = _gsRom32(rom, gsSkinRoom + c * GS_SKIN_SLOT) & 0x01FFFFFF;
	int p = 0, i, j, x, y;
	for (; p < 64 * 64 && at < gba->memory.romSize && rom[at]; ++at) {
		if (rom[at] > 0xDF) {
			p += rom[at] - 0xDF;
		} else {
			px[p++] = rom[at];
		}
	}
	int left = gsSkins[skin].headX, top = gsSkins[skin].headY;
	if (!top) {
		// The highest 20 lines' middle.
		int sum = 0, n = 0, first = -1;
		for (i = 0; i < 64 * 64 && (first < 0 || i < (first + 20) * 64); ++i) {
			if (px[i]) {
				first = first < 0 ? i / 64 : first;
				sum += i % 64;
				++n;
			}
		}
		if (!n) {
			return 0;
		}
		left = sum / n - 16;
		top = first - 1;
	}
	left = left < 0 ? 0 : left > 32 ? 32 : left;
	top = top < 0 ? 0 : top > 32 ? 32 : top;
	// Its 14 most used colours (0 is clear in a sprite, 1 the background).
	uint16_t uses[0xE0] = { 0 };
	uint8_t pick[16] = { 0 }, to[0xE0] = { 1 };
	for (y = 0; y < 32; ++y) {
		for (x = 0; x < 32; ++x) {
			++uses[px[(top + y) * 64 + left + x]];
		}
	}
	int n = 2;
	for (; n < 16; ++n) {
		int best = 0;
		for (i = 1; i < 0xE0; ++i) {
			if (uses[i] && !to[i] && (!best || uses[i] > uses[best])) {
				best = i;
			}
		}
		if (!best) {
			break;
		}
		pick[n] = best;
		to[best] = n;
	}
	for (i = 1; i < 0xE0; ++i) {
		int c1 = _gsFormIn16(colours + i * 2), far = 1 << 30;
		for (j = 2; uses[i] && !to[i] && j < n; ++j) {
			int c2 = _gsFormIn16(colours + pick[j] * 2);
			int r = (c1 & 31) - (c2 & 31), g = ((c1 >> 5) & 31) - ((c2 >> 5) & 31), b = ((c1 >> 10) & 31) - ((c2 >> 10) & 31);
			if (r * r + 2 * g * g + b * b < far) {
				far = r * r + 2 * g * g + b * b;
				uses[0] = j;
			}
		}
		if (uses[i] && !to[i]) {
			to[i] = uses[0];
		}
	}
	memset(out, 0, 32);
	_gsFormOut16(out + 2, 0x3D08); // a dark blue
	for (i = 2; i < n; ++i) {
		memcpy(out + i * 2, colours + pick[i] * 2, 2);
	}
	static const struct { uint8_t bits; uint16_t code; } codes[17] = { // first bit lowest
		{ 1, 0 }, { 3, 1 }, { 4, 5 }, { 4, 13 }, { 4, 3 }, { 4, 11 }, { 4, 7 }, { 6, 15 }, { 6, 47 }, { 6, 31 }, { 8, 63 }, { 8, 191 },
		{ 8, 127 }, { 10, 255 }, { 10, 767 }, { 10, 511 }, { 10, 1023 }
	};
	uint8_t list[16];
	for (i = 0; i < 16; ++i) {
		list[i] = i;
	}
	uint32_t buf = 0;
	int have = 0, size = 32;
	for (i = 0; i <= 32 * 32; ++i) {
		int k = 16;
		if (i < 32 * 32) {
			const uint8_t v = to[px[(top + i / 32) * 64 + left + i % 32]];
			for (k = 0; list[k] != v; ++k) {
			}
			memmove(list + 1, list, k);
			list[0] = v;
		}
		buf |= (uint32_t) codes[k].code << have;
		for (have += codes[k].bits; have >= 8; have -= 8, buf >>= 8) {
			if (size >= GS_FACE_MAX - 4) {
				return 0;
			}
			out[size++] = buf;
		}
	}
	out[size++] = buf;
	return size;
}

// The characters' faces: the list's copy with theirs changed, from the first
// skin on.
static void _gsSkinFaces(struct GBA* gba) {
	uint8_t* rom = (uint8_t*) gba->memory.rom;
	uint8_t* copy = rom + gsSkinRoom + GS_SKIN_FACES;
	uint8_t* own = copy + GS_FACES_SIZE + GS_LEADER_CHARS * GS_FACE_MAX; // the characters' offsets as they were
	uint32_t at = 0x08000000 + gsSkinRoom + GS_SKIN_FACES, was = _gsRom32(rom, GS_SKIN_ASSETS + GS_FACES * 4);
	int c;
	for (c = 0; c < GS_LEADER_CHARS && !gsSkin[c]; ++c) {
	}
	if (was != at) {
		if (c == GS_LEADER_CHARS) {
			return;
		}
		const uint8_t* list = rom + (was & 0x01FFFFFF);
		if ((was & 0x01FFFFFF) + GS_FACES_SIZE > gba->memory.romSize || list[0] != 0xC0 || list[1] || _gsFormIn16(list + 90 * 2) != 0x8570) {
			return; // another list
		}
		memcpy(copy, list, GS_FACES_SIZE);
		for (c = 0; c < GS_LEADER_CHARS; ++c) {
			memcpy(own + c * 2, list + GS_FACE_OF(c) * 2, 2);
		}
		memcpy(rom + GS_SKIN_ASSETS + GS_FACES * 4, &at, 4);
	}
	for (c = 0; c < GS_LEADER_CHARS; ++c) {
		uint32_t to = _gsFormIn16(own + c * 2);
		if (gsSkins[gsSkin[c]].face) {
			to = _gsFormIn16(copy + gsSkins[gsSkin[c]].face * 2);
		} else if (gsSkin[c] && _gsSkinFace(gba, c, gsSkin[c], copy + GS_FACES_SIZE + c * GS_FACE_MAX)) {
			to = GS_FACES_SIZE + c * GS_FACE_MAX;
		}
		_gsFormOut16(copy + GS_FACE_OF(c) * 2, to);
	}
}

// The battle sprites' records, for the next battle, and the sprites up now.
static void _gsSkinBattle(struct GBA* gba) {
	if (!gsSkinOk) {
		return;
	}
	uint8_t* rom = (uint8_t*) gba->memory.rom;
	uint32_t want[GS_SKIN_LAST - GS_SKIN_FIRST + 1];
	int c, i;
	static uint8_t faces[GS_LEADER_CHARS]; // whose are in
	for (c = 0; c < GS_LEADER_CHARS; ++c) {
		if (gsSkin[c] && gsSkinBuilt[c] != gsSkin[c]) {
			if (_gsSkinBuild(gba, c, gsSkin[c])) {
				gsSkinBuilt[c] = gsSkin[c];
			} else {
				gsSkin[c] = gsSkinBuilt[c] = 0;
			}
		}
		for (i = gsSkinBody[c]; i < gsSkinBody[c + 1]; ++i) {
			uint32_t at = GS_SKIN_TABLES + (i - GS_SKIN_FIRST) * GS_SKIN_FRAMES * 4;
			if (gsSkin[c]) {
				at = 0x08000000 + gsSkinRoom + (i == gsSkinBody[c] ? c : GS_LEADER_CHARS) * GS_SKIN_SLOT;
			}
			want[i - GS_SKIN_FIRST] = at;
			memcpy(rom + GS_SKIN_RECORDS + i * 0x14 + 12, &at, 4);
		}
	}
	const uint32_t list = _gsRom32(rom, GS_SKIN_ASSETS + GS_FACES * 4);
	if (memcmp(faces, gsSkin, sizeof(faces)) || (gsSkinFresh && list != 0x08000000 + gsSkinRoom + GS_SKIN_FACES)) {
		memcpy(faces, gsSkin, sizeof(faces));
		_gsSkinFaces(gba);
		gsSkinFresh = false;
	}
	if ((gba->memory.io[0] & 7) != 1) {
		return;
	}
	uint32_t base;
	memcpy(&base, (const uint8_t*) gba->memory.iwram + gsL.states, 4);
	if ((base >> 24) != 2 || (base & 0xFFFFFF) + 64 * 0x18 > 0x40000) {
		return;
	}
	uint8_t* d = (uint8_t*) gba->memory.wram + (base & 0x3FFFF);
	for (i = 0; i < 64; ++i, d += 0x18) {
		int id = (d[0] | (d[1] << 8)) & 0xFFF;
		uint32_t frames;
		memcpy(&frames, d + 8, 4);
		if (id >= GS_SKIN_FIRST && id <= GS_SKIN_LAST && (frames >> 24) == 8 && frames != want[id - GS_SKIN_FIRST]) {
			memcpy(d + 8, &want[id - GS_SKIN_FIRST], 4);
		}
	}
}

static void _gsSkinPath(struct GBA* gba, char* path, size_t len) {
	snprintf(path, len, "sdmc:/3ds/mgba/skins_%.4s.txt", (const char*) gba->memory.rom + 0xAC);
}

static void _gsSkinSave(struct GBA* gba) {
	char path[64];
	_gsSkinPath(gba, path, sizeof(path));
	int c;
	FILE* f = fopen(path, "w");
	for (c = 0; f && c < GS_LEADER_CHARS; ++c) {
		fprintf(f, "%s\n", gsSkins[gsSkin[c]].name);
	}
	if (f) {
		fprintf(f, "%d\n", gsSkinMode);
		fclose(f);
	}
}

// (`end`: where the leader's tables start.)
static void _gsSkinSetup(struct GBA* gba, uint32_t end) {
	gsSkinOk = false;
	if (!gsL.gs2 || end < GS_SKIN_ROOM + 4) {
		return;
	}
	uint8_t* rom = (uint8_t*) gba->memory.rom;
	gsSkinRoom = (end - GS_SKIN_ROOM) & ~3u;
	uint8_t* tag = rom + gsSkinRoom + GS_SKIN_ROOM - 0x10;
	const bool ours = !memcmp(tag, "GSKN", 4);
	uint32_t i;
	for (i = 0; !ours && i < GS_SKIN_ROOM; ++i) {
		if (rom[gsSkinRoom + i]) {
			return; // not free
		}
	}
	for (i = GS_SKIN_FIRST; i <= GS_SKIN_LAST; ++i) {
		const uint8_t* rec = rom + GS_SKIN_RECORDS + i * 0x14;
		uint32_t at = _gsRom32(rec, 12);
		if (rec[0] != 64 || rec[1] != 64 || rec[10] ||
		    (at != GS_SKIN_TABLES + (i - GS_SKIN_FIRST) * GS_SKIN_FRAMES * 4 && !(ours && at - 0x08000000 - gsSkinRoom < GS_SKIN_ROOM))) {
			return;
		}
	}
	// The weapons' empty frame.
	const uint32_t none = gsSkinRoom + GS_LEADER_CHARS * GS_SKIN_SLOT;
	const uint32_t noneAt = 0x08000000 + none + 0x100;
	memset(rom + none + 0x100, 0xFF, 128);
	rom[none + 0x100 + 128] = 0;
	for (i = 0; i < GS_SKIN_FRAMES; ++i) {
		memcpy(rom + none + i * 4, &noneAt, 4);
	}
	memcpy(tag, "GSKN", 4);
	memset(gsSkin, 0, sizeof(gsSkin));
	memset(gsSkinBuilt, 0, sizeof(gsSkinBuilt));
	gsSkinFieldBuilt = 0;
	int extras = 0;
	mCoreConfigGetIntValue(&gsSkinRunner->config, "gsExtras", &extras);
	char path[64], line[48];
	_gsSkinPath(gba, path, sizeof(path));
	FILE* f = extras == 1 ? fopen(path, "r") : NULL;
	int c, k;
	for (c = 0; f && c < GS_LEADER_CHARS && fgets(line, sizeof(line), f); ++c) {
		line[strcspn(line, "\r\n")] = '\0';
		for (k = 1; k < GS_SKINS; ++k) {
			if (!strcmp(line, gsSkins[k].name)) {
				gsSkin[c] = k;
			}
		}
	}
	if (f) {
		if (fscanf(f, "%d", &k) == 1 && k >= 0 && k <= 2) {
			gsSkinMode = k;
		}
		fclose(f);
	}
	gsSkinOk = gsSkinFresh = true;
	_gsSkinBattle(gba);
}

static void _gsLeaderSetup(struct mGUIRunner* runner) {
	gsSkinRunner = runner;
	gsSkinOk = false;
	gsLeaderOk = false;
	struct GBA* gba = runner->core->board;
	const struct GBACartridge* cart = (const struct GBACartridge*) gba->memory.rom;
	uint8_t* rom = (uint8_t*) gba->memory.rom;
	uint32_t romSize = gba->memory.romSize;
	// The game's numbers (the comment above has their meaning).
	bool gs2 = gsRomIsGs2((const char*) &cart->id, romSize);
	if (gs2) {
		gsL = (struct GSLeaderGame) {
			.table = 0x300000, .chars = 8, .base = 4, .party = 0x458, .states = 0x000C, .menu = 0x3015A, .menu2 = 0x3015A,
			.frames = 204, .anims = 31, .gs2 = true
		};
	} else if (gsIsGoldenSun) {
		// Spain's table, and Reloaded 1's and the English one's (the same
		// entries, the data moved).
		gsL = (struct GSLeaderGame) {
			.table = 0x187824, .chars = 4, .base = 0, .party = 0x438, .states = 0x1E5C, .menu = 0x30172, .menu2 = 0x30172,
			.frames = 210, .anims = 25, .gs2 = false
		};
		if (gsRomGameOf((const char*) &cart->id, romSize) != GS_GAME_SPAIN) {
			gsL.table = 0x185024;
		}
	} else {
		return;
	}
	uint32_t frames[GS_LEADER_CHARS], anims[GS_LEADER_CHARS];
	int k;
	for (k = 0; k < gsL.chars; ++k) {
		const uint8_t* e = rom + gsL.table + k * 0x14;
		if (e[0] != 32 || e[1] != 32 || e[4] != 5) {
			return;
		}
		memcpy(&frames[k], e + 12, 4);
		memcpy(&anims[k], e + 16, 4);
		gsLeaderPacking[k] = e[10];
		if ((frames[k] & 0x01FFFFFF) + gsL.frames * 4 > romSize || (anims[k] & 0x01FFFFFF) + gsL.anims * 4 > romSize) {
			return;
		}
	}
	memcpy(gsLeaderOwn, frames, sizeof(frames));
	memcpy(gsLeaderOwnAnims, anims, sizeof(anims));
	int n = gsL.frames;
	// Room at the ROM's end: zeros, or our tables from an earlier setup (the
	// config is reloaded after every pause), marked by a tag after them.
	uint32_t room = (romSize - (gsL.chars - 1) * n * 4 - 64) & ~3u;
	uint8_t* tag = rom + room + (gsL.chars - 1) * n * 4;
	if (memcmp(tag, "GSLD", 4)) {
		uint32_t i;
		for (i = room; i < romSize; ++i) {
			if (rom[i]) {
				return; // not free
			}
		}
	}
	const uint8_t* baseList = rom + (anims[gsL.base] & 0x01FFFFFF);
	const uint8_t* baseFrames = rom + (frames[gsL.base] & 0x01FFFFFF);
	int a, f;
	// La Edad Perdida: what Golden Sun's rules below take from Isaac's frame
	// numbers comes from the walker's own animations instead. Each frame of
	// a 5-direction pose has its direction; the stairs are animations 23-26
	// (25 going down into one, its back shown; the rest arrivals).
	int8_t* const dirOf = gsLeaderDir;
	bool* const back = gsLeaderBack;
	static bool stairs[GS_LEADER_FRAMES_MAX];
	memset(dirOf, -1, sizeof(gsLeaderDir));
	memset(stairs, 0, sizeof(stairs));
	memset(back, 0, sizeof(gsLeaderBack));
	for (a = 0; a < gsL.anims; ++a) {
		uint32_t si;
		memcpy(&si, baseList + a * 4, 4);
		int fi[16];
		bool singleI;
		int ni = _gsLeaderScript(rom, romSize, si, fi, &singleI);
		int j, d;
		for (j = 0; j < ni; ++j) {
			if (singleI) {
				if (fi[j] < n && gsL.gs2 && a >= 23 && a <= 26) {
					stairs[fi[j]] = true;
					back[fi[j]] = a == 25;
				}
				continue;
			}
			for (d = 0; d < 5; ++d) {
				if (fi[j] + d < n && dirOf[fi[j] + d] < 0) {
					dirOf[fi[j] + d] = d;
				}
			}
		}
	}
	if (!gsL.gs2) {
		for (f = 180; f <= 191; ++f) {
			stairs[f] = true;
			back[f] = f >= 184 && f <= 187;
		}
	}
	// Frames tables sit one after another: a character's ends at the next
	// one's (or where the entries stop being ROM pointers).
	for (k = 0; k < gsL.chars; ++k) {
		if (k == gsL.base) {
			gsLeaderTable[k] = frames[k];
			continue;
		}
		int map[GS_LEADER_FRAMES_MAX];
		for (f = 0; f < n; ++f) {
			map[f] = -1;
		}
		uint32_t* out = (uint32_t*) (rom + room + (k - (k > gsL.base)) * n * 4);
		const uint8_t* kFrames = rom + (frames[k] & 0x01FFFFFF);
		// The leader's own frame count (Garet 93, Ivan 76, Mia 77 in Golden
		// Sun). Indices past it would hand the game graphics data as pointers.
		int count = 0;
		int limit = GS_LEADER_FRAMES_MAX;
		int h;
		for (h = 0; h < gsL.chars; ++h) {
			uint32_t next = frames[h] & 0x01FFFFFF, mine = frames[k] & 0x01FFFFFF;
			if (next > mine && (int) ((next - mine) / 4) < limit) {
				limit = (next - mine) / 4;
			}
		}
		while (count < limit) {
			uint32_t p;
			memcpy(&p, kFrames + count * 4, 4);
			if ((p >> 24) != 0x08 || (p & 0x01FFFFFF) >= romSize) {
				break;
			}
			++count;
		}
		if (count < 5) {
			return;
		}
		const uint8_t* list = rom + (anims[k] & 0x01FFFFFF);
		// Its frames that start a 5-direction pose: not one shown on its own
		// (an F0 script's; Garet's 90-92, arms up, also sit in a normal
		// script, whose directions would run past his last frame).
		bool lone[GS_LEADER_FRAMES_MAX] = { false };
		for (a = 0; a < gsL.anims; ++a) {
			uint32_t sk;
			memcpy(&sk, list + a * 4, 4);
			int fk[16];
			bool singleK;
			int nk = _gsLeaderScript(rom, romSize, sk, fk, &singleK);
			int j;
			for (j = 0; singleK && j < nk; ++j) {
				if (fk[j] < GS_LEADER_FRAMES_MAX) {
					lone[fk[j]] = true;
				}
			}
		}
		for (a = 0; a < gsL.anims; ++a) {
			uint32_t si, sk;
			memcpy(&si, baseList + a * 4, 4);
			memcpy(&sk, list + a * 4, 4);
			int fi[16], fk[16];
			bool singleI, singleK;
			int ni = _gsLeaderScript(rom, romSize, si, fi, &singleI);
			int nk = _gsLeaderScript(rom, romSize, sk, fk, &singleK);
			if (!ni || ni != nk || singleI != singleK || (!singleK && !_gsLeaderPosed(fk, nk, lone, count))) {
				continue;
			}
			int j, d;
			for (j = 0; j < ni; ++j) {
				for (d = 0; d < (singleI ? 1 : 5); ++d) {
					if (fi[j] + d < n && map[fi[j] + d] < 0) {
						map[fi[j] + d] = fk[j] + d;
					}
				}
			}
		}
		// Then the animations whose lengths differ (pushing is Isaac's own,
		// the others walk instead): the walker's poses take the leader's in
		// turn, in the same direction, where nothing matched them above.
		// Where the leader's is a single frame or nothing (Isaac's landing
		// after a jump, anim 18), the leader stands facing the same way.
		for (a = 0; a < gsL.anims; ++a) {
			uint32_t si, sk;
			memcpy(&si, baseList + a * 4, 4);
			memcpy(&sk, list + a * 4, 4);
			int fi[16], fk[16];
			bool singleI, singleK;
			int ni = _gsLeaderScript(rom, romSize, si, fi, &singleI);
			int nk = _gsLeaderScript(rom, romSize, sk, fk, &singleK);
			if (!ni) {
				continue;
			}
			if (singleI) {
				// Single frames (casting Psynergy; Isaac's 135-143): the
				// leader's own frames for that animation in turn, facing
				// front if they are poses. The stairs are below.
				if (!nk || (!singleK && !_gsLeaderPosed(fk, nk, lone, count))) {
					continue;
				}
				int j;
				for (j = 0; j < ni; ++j) {
					if (fi[j] < n && !stairs[fi[j]] && map[fi[j]] < 0) {
						map[fi[j]] = fk[j % nk];
					}
				}
				continue;
			}
			bool stand = !nk || singleK || !_gsLeaderPosed(fk, nk, lone, count);
			int j, d;
			for (j = 0; j < ni; ++j) {
				for (d = 0; d < 5; ++d) {
					if (fi[j] + d < n && map[fi[j] + d] < 0) {
						map[fi[j] + d] = (stand ? 0 : fk[j % nk]) + d;
					}
				}
			}
		}
		for (f = 0; f < n; ++f) {
			if (map[f] >= 0 && map[f] < count) {
				memcpy(&out[f], kFrames + map[f] * 4, 4);
			} else if (gsL.gs2 ? dirOf[f] >= 0 : f < 135) {
				// A pose's frame: the leader standing that way.
				memcpy(&out[f], kFrames + (gsL.gs2 ? dirOf[f] : f % 5) * 4, 4);
			} else if (gsLeaderIsaacSpecial) {
				memcpy(&out[f], baseFrames + f * 4, 4);
			} else {
				// Back (frame 4) going down a stairway; front (frame 0) for
				// the rest: the arrivals after the stairs and the frames no
				// animation lists, which scenes set themselves (Isaac's
				// 192-209, getting a djinn).
				memcpy(&out[f], kFrames + (back[f] ? 4 : 0) * 4, 4);
			}
		}
		gsLeaderTable[k] = 0x08000000 + room + (k - (k > gsL.base)) * n * 4;
	}
	memcpy(tag, "GSLD", 4);
	gsLeaderOk = true;
	_gsSkinSetup(gba, room);
#ifdef GS_PERF_LOG
	gsLeaderForce = -1;
	FILE* lf = fopen("sdmc:/3ds/mgba/leader.on", "r");
	if (lf) {
		int c = fgetc(lf);
		if (c >= '0' && c < '0' + gsL.chars) {
			gsLeaderForce = c - '0';
		}
		fclose(lf);
	}
#endif
}

// Every frame: the walker's state (his id, list and scripts) gets the
// wanted leader's frames table (his own with the option off).
static void _gsLeaderUpdate(struct mGUIRunner* runner) {
	if (!gsLeaderOk) {
		return;
	}
	struct GBA* gba = runner->core->board;
	if ((gba->memory.io[0] & 7) == 1) {
		_gsSkinBattle(gba);
		return; // battles reuse that memory
	}
	const uint8_t* ew = (const uint8_t*) gba->memory.wram;
	bool menu = ew[gsL.menu] || ew[gsL.menu2];
	if (menu && !gsL.gs2) {
		return; // the menus' party sprites are the characters themselves
	}
	int lead = gsLeaderSprite ? ((const uint8_t*) gba->memory.wram)[gsL.party] : gsL.base;
	if (menu) {
		// La Edad Perdida's menu shows the walker's own sprite state as his
		// picture: it gets his frames back while the menu is up.
		lead = gsL.base;
	}
	if (lead >= gsL.chars) {
		lead = gsL.base;
	}
	if (gsLeaderForce >= 0 && !menu) {
		lead = gsLeaderForce;
	}
	uint32_t base;
	memcpy(&base, (const uint8_t*) gba->memory.iwram + gsL.states, 4);
	uint8_t* states;
	if ((base >> 24) == 3 && (base & 0xFFFFFF) + 64 * 0x18 <= 0x8000) {
		states = (uint8_t*) gba->memory.iwram + (base & 0x7FFF);
	} else if ((base >> 24) == 2 && (base & 0xFFFFFF) + 64 * 0x18 <= 0x40000) {
		states = (uint8_t*) gba->memory.wram + (base & 0x3FFFF);
	} else {
		return;
	}
	int o;
	for (o = 0; o < 64; ++o) {
		uint8_t* d = states + o * 0x18;
		int id = d[0] | (d[1] << 8);
		if (id >= gsL.chars || d[4] != 5) {
			continue;
		}
		uint32_t frames, anims;
		memcpy(&frames, d + 8, 4);
		memcpy(&anims, d + 12, 4);
		// States saved by earlier builds, which swapped ids and lists: a
		// party state running another character's list gets its own back,
		// at the same animation (frames go with it below).
		if (anims != gsLeaderOwnAnims[id]) {
			int h;
			for (h = 0; h < gsL.chars && anims != gsLeaderOwnAnims[h]; ++h) {
			}
			if (h == gsL.chars) {
				continue;
			}
			uint32_t script, start, best = 0;
			memcpy(&script, d + 16, 4);
			const uint8_t* from = (const uint8_t*) gba->memory.rom + (anims & 0x01FFFFFF);
			int a, anim = 0;
			for (a = 0; a < gsL.anims; ++a) {
				memcpy(&start, from + a * 4, 4);
				if (start <= script && start >= best) {
					best = start;
					anim = a;
				}
			}
			memcpy(&script, (const uint8_t*) gba->memory.rom + (gsLeaderOwnAnims[id] & 0x01FFFFFF) + anim * 4, 4);
			memcpy(d + 12, &gsLeaderOwnAnims[id], 4);
			memcpy(d + 16, &script, 4);
		}
		uint32_t want = id == gsL.base ? gsLeaderTable[lead] : gsLeaderOwn[id];
		if (id == gsL.base && !menu && gsSkinOk && gsSkin[lead] && gsSkins[gsSkin[lead]].field) {
			want = _gsSkinField(gba, gsSkins[gsSkin[lead]].field);
			if (frames != want) {
				memcpy(d + 8, &want, 4);
			}
			d[7] = gsSkinFieldPacking;
			continue;
		}
		if (frames != want) {
			memcpy(d + 8, &want, 4);
		}
		// The frames' packing goes with them.
		d[7] = gsLeaderPacking[id == gsL.base ? lead : id];
	}
}

// Golden Sun -> La Edad Perdida transfer by Gold password, within each pair:
// the originals (AGSS -> AGFS) and the Reloaded hacks (AGSI -> AGFI). GS1's
// password screen builds its 260 characters (indices into the game's
// 64-letter alphabet) in IWRAM 0x03007C7C; once they hold still for half a
// second they go to the SD. La Edad Perdida's Gold entry keeps them at EWRAM
// 0x0200A73E (99 = empty) and the page on screen (50) at 0x02036E80: when
// both are empty, the saved password is written in and the player confirms.
#define GS_XFER_LEN 260
#define GS_XFER_EMPTY 99
#define GS_XFER_PAGE 50
enum { GS_XFER_NONE, GS_XFER_SEND, GS_XFER_RECEIVE };
static int gsXferRole = GS_XFER_NONE;
static const char* gsXferPath = NULL;
static uint8_t gsXferPassword[GS_XFER_LEN];
static bool gsXferHave = false;
// La Edad Perdida's Gold entry (EWRAM offset): 12 bytes later in the English
// one (0x0200A74A; its page at 0x02036E80 as in Spain's).
static uint32_t gsXferEntry = 0xA73E;
static uint8_t gsXferCandidate[GS_XFER_LEN];
static int gsXferStable = 0;
// GS1's title menu hides Send behind Left+R+B: while the menu is up a button
// on the bottom screen offers it, and touching it presses those keys for
// the player (frames of the sequence so far, -1 when not pressing).
static int gsXferReveal = -1;
static bool gsXferButton = false;
#define GS_XFER_REVEAL_FRAMES 60
#define GS_XFER_BUTTON_Y 168

// Random battles (config gsEncounters: 0 on, 1 off, 2 at 50%, 3 at 25%),
// switched from the menu or by touching the label at the bottom right of the
// bottom screen in the field (on, 50%, 25%, off, on...). The field's encounter step adds each step's amount to a counter and
// starts a battle once it reaches a threshold; the battle start clears it
// (GSRecomp's notes). Off keeps that counter at 0 every frame, so random
// battles never come; story battles don't use it. 50% and 25% let only that
// share of each frame's rise stay, so a battle takes two or four times the
// steps. The counter is at EWRAM
// 0x02000478 in Golden Sun and Reloaded, 0x02000498 in La Edad Perdida and
// Reloaded 2 (the same in every region).
#define GS_ENC_BTN_X 180
#define GS_ENC_BTN_Y 182
#define GS_ENC_BTN_W 140
#define GS_ENC_BTN_H 29
// The battle rewards label right below it (config gsRewards: x1, x1.5, x2,
// x3, x4; arm.c gsRewardSetHalves), cycled the same way.
#define GS_REW_BTN_Y (GS_ENC_BTN_Y + GS_ENC_BTN_H)
#define GS_REW_BTN_H 29
static int gsRewardMode = 0; // gsRewards
static void _gsRewardApply(void) {
	extern void gsRewardSetHalves(int halves);
	static const int halves[5] = { 2, 3, 4, 6, 8 };
	gsRewardSetHalves(halves[gsRewardMode]);
}
static uint32_t gsEncCounter = 0; // EWRAM offset; 0 when not a Golden Sun game
static int gsEncMode = 0; // gsEncounters
static uint32_t gsEncLast = 0; // the counter as left last frame
static bool gsEncTracking = false; // gsEncLast is from the field's last frame
static bool gsEncButton = false; // shown this frame (field or world map)
// Configure > Switches on bottom screen (config gsSwitches: 0 show, 1 hide):
// hidden, the two labels aren't drawn or touched; the settings still apply.
static bool gsEncLabelsShown = true;
// gui-font.c: an outlined right-aligned label, drawn grouped by font sheet.
void gsFontPrintOutlined(struct GUIFont* font, int x, int y, uint32_t outline, uint32_t color, const char* text);

// The rewards label is up in battles too (they count when it is won), higher.
#define GS_REW_BATTLE_Y 138
static bool gsRewShown = false;
static int gsRewY = GS_REW_BTN_Y;

static bool _gsRewButtonContains(int x, int y) {
	return gsRewShown && x >= GS_ENC_BTN_X && x < GS_ENC_BTN_X + GS_ENC_BTN_W &&
	    y >= gsRewY && y < gsRewY + GS_REW_BTN_H - 1;
}

static bool _gsEncOnlyContains(int x, int y) {
	return gsEncButton && x >= GS_ENC_BTN_X && x < GS_ENC_BTN_X + GS_ENC_BTN_W &&
	    y >= GS_ENC_BTN_Y && y < GS_ENC_BTN_Y + GS_ENC_BTN_H;
}

// Configure > Music, enemies, team... (config gsExtras: 0 hide, 1 show): the
// lists further down.
static bool gsExtrasOn = false;
static bool gsBgmContains(int x, int y);
static bool gsWindowUp = false; // the game's, on the bottom screen
static bool gsTeamOpen = false; // the team panel covers the bottom screen
static bool gsTeamTouch = false; // the touch that closed it isn't over
// For gs-minimap.c: a touch on either label isn't a minimap zoom.
bool gsEncButtonContains(int x, int y) {
	return gsTeamOpen || gsTeamTouch || gsBgmContains(x, y) || _gsEncOnlyContains(x, y) || _gsRewButtonContains(x, y);
}

static void _gsXferSetup(const char* code, size_t romSize) {
	gsXferRole = GS_XFER_NONE;
	gsXferStable = 0;
	gsXferHave = false;
	// (The English pair, AGSE -> AGFE, as the originals: the same RAM layout,
	// and the password file the same, so one game's password reaches the
	// other language's too.)
	if (!memcmp(code, "AGSS", 4) || !memcmp(code, "AGSE", 4) || (!memcmp(code, "AGSI", 4) && romSize > 0x800000)) {
		gsXferRole = GS_XFER_SEND;
	} else if (gsRomIsGs2(code, romSize)) {
		gsXferRole = GS_XFER_RECEIVE;
		gsXferEntry = !memcmp(code, "AGFE", 4) ? 0xA74A : 0xA73E;
	} else {
		return;
	}
	gsXferPath = code[3] == 'I' ? "sdmc:/3ds/mgba/gs_password_hard.bin" : "sdmc:/3ds/mgba/gs_password_normal.bin";
	FILE* f = fopen(gsXferPath, "rb");
	if (f) {
		gsXferHave = fread(gsXferPassword, 1, GS_XFER_LEN, f) == GS_XFER_LEN;
		fclose(f);
	}
}

static bool _gsXferAll(const uint8_t* p, int n, uint8_t value) {
	int i;
	for (i = 0; i < n; ++i) {
		if (p[i] != value) {
			return false;
		}
	}
	return true;
}

static void _gsXferUpdate(struct mGUIRunner* runner) {
	if (gsXferRole == GS_XFER_NONE) {
		return;
	}
	struct GBA* gba = runner->core->board;
	if (gsXferRole == GS_XFER_RECEIVE) {
		uint8_t* entry = (uint8_t*) gba->memory.wram + gsXferEntry;
		uint8_t* page = (uint8_t*) gba->memory.wram + 0x36E80;
		if (gsXferHave && _gsXferAll(entry, GS_XFER_LEN, GS_XFER_EMPTY) && _gsXferAll(page, GS_XFER_PAGE, GS_XFER_EMPTY)) {
			memcpy(entry, gsXferPassword, GS_XFER_LEN);
			memcpy(page, gsXferPassword, GS_XFER_PAGE);
		}
		return;
	}
	// The title menu: its picture's layers, 3 icons in its count and 9 in
	// the value after (the password screen has 3 and 7).
	const uint8_t* ew = (const uint8_t*) gba->memory.wram;
	gsXferButton = gba->memory.io[0] == 0x1540 && gba->memory.io[6] == 0x0681 && ew[0x3684A] == 3 && ew[0x3684C] == 9;
	if (gsXferButton) {
		// ... and nothing on BG0 above the icon bar (the English game's password
		// pages hold those same values, under windows from the top).
		const uint16_t* bg0 = (const uint16_t*) ((const uint8_t*) gba->video.vram + ((gba->memory.io[4] >> 8) & 0x1F) * 0x800);
		int k;
		for (k = 0; k < 32 * 8 && gsXferButton; ++k) {
			gsXferButton = !(bg0[k] & 0x3FF);
		}
	}
	// The touch's start (input is scanned more than once a frame, so
	// hidKeysDown can miss it).
	static bool touching = false;
	bool touched = (hidKeysHeld() & KEY_TOUCH) && !touching;
	touching = hidKeysHeld() & KEY_TOUCH;
	if (gsXferButton && gsXferReveal < 0 && touched) {
		touchPosition touch;
		hidTouchRead(&touch);
#ifdef GS_PERF_LOG
		FILE* lf = fopen("sdmc:/3ds/mgba/xfer.log", "a");
		if (lf) {
			fprintf(lf, "touch %d,%d\n", touch.px, touch.py);
			fclose(lf);
		}
#endif
		if (touch.py >= GS_XFER_BUTTON_Y) {
			gsXferReveal = 0;
		}
	}
	if (gsXferReveal >= 0) {
		// Left+R held, B tapped in the middle (as long as by hand: the menu
		// misses a shorter press).
		mGUIExtraKeys |= (1 << GBA_KEY_LEFT) | (1 << GBA_KEY_R);
		if (gsXferReveal >= 24 && gsXferReveal < 34) {
			mGUIExtraKeys |= 1 << GBA_KEY_B;
		}
#ifdef GS_PERF_LOG
		FILE* lf = fopen("sdmc:/3ds/mgba/xfer.log", "a");
		if (lf) {
			fprintf(lf, "reveal %d keys %X keyinput %X\n", gsXferReveal, mGUIExtraKeys, gba->memory.io[0x130 >> 1]);
			fclose(lf);
		}
#endif
		if (++gsXferReveal == GS_XFER_REVEAL_FRAMES) {
			gsXferReveal = -1;
		}
	}
	// A password: every character a letter, few of them the first one (the
	// stack there otherwise holds addresses and zeros).
	const uint8_t* pw = (const uint8_t*) gba->memory.iwram + 0x7C7C;
	int i, zeros = 0;
	for (i = 0; i < GS_XFER_LEN && pw[i] < 64; ++i) {
		zeros += !pw[i];
	}
	if (i < GS_XFER_LEN || zeros > 16) {
		gsXferStable = 0;
		return;
	}
	if (!gsXferStable || memcmp(pw, gsXferCandidate, GS_XFER_LEN)) {
		memcpy(gsXferCandidate, pw, GS_XFER_LEN);
		gsXferStable = 1;
		return;
	}
	if (++gsXferStable != 30 || (gsXferHave && !memcmp(gsXferCandidate, gsXferPassword, GS_XFER_LEN))) {
		return;
	}
	FILE* f = fopen(gsXferPath, "wb");
	if (f) {
		if (fwrite(gsXferCandidate, 1, GS_XFER_LEN, f) == GS_XFER_LEN) {
			memcpy(gsXferPassword, gsXferCandidate, GS_XFER_LEN);
			gsXferHave = true;
		}
		fclose(f);
	}
}

// With menus on the bottom screen, the top one shows the picture taken when
// the menu opened (gsMenuSnap, and the stereo sprite layer's) while one of
// its full-screen pages is up: the game reuses VRAM and palettes for those
// and hides the people (some frames before the page covers the screen),
// which its windows used to cover. The main menu bar stays live.
static bool gsTopFrozen = false;
// The snapshot has been taken for the menu that's up.
static bool gsMenuSnapTaken = false;
// For perf_history / frames.log (gui-runner): the menu flag read this frame and
// whether the top screen showed the snapshot.
uint8_t gsUiMenuFlagNow;
bool gsTopFrozenNow;
static mColor* gsMenuSnap = NULL;
static uint16_t* gsMenuSpriteSnap = NULL;
static bool gsMenuSnapSprite = false;
// Scene sprites on screen in the snapshot: fewer now means the game has
// started hiding them for a menu page.
static int gsMenuSnapScene = 0;
// A menu is up and the snapshot taken: _drawFrame decides per frame.
static bool gsMenuSnapLive = false;
bool gsMinimapInit(void);
void gsMinimapGameLoaded(struct mCore* core, int sprites);
void gsMinimapDraw(struct mCore* core, C3D_RenderTarget* target);
void gsUiDraw(C3D_RenderTarget* target);
#define GS_STEREO_MAX_OFFSET 10
// Configure > 3D depth (config gsDepth): the sprites float in front of the
// screen, the picture sinks behind it with them at the screen itself, or
// each goes where the next two options say, in tenths of the maximum: the
// sprites (gsDepthSprites) from 0, all the way in, by 10, at the screen, to
// 20, all the way out; the picture (gsDepthIn) from 0 to 10 in. The sprites
// never go behind the picture.
enum { GS_DEPTH_OUT, GS_DEPTH_IN, GS_DEPTH_HALF };
#define GS_DEPTH_SPRITES 6
#define GS_DEPTH_PICTURE 8
static int gsDepthOut = GS_DEPTH_SPRITES - 10, gsDepthIn = GS_DEPTH_PICTURE; // tenths; the first below 0 is in
static void _gsDepthSetup(const struct mCoreConfig* config) {
	int mode = GS_DEPTH_HALF, sprites = GS_DEPTH_SPRITES, picture = GS_DEPTH_PICTURE;
	mCoreConfigGetIntValue(config, "gsDepth", &mode);
	mCoreConfigGetIntValue(config, "gsDepthSprites", &sprites);
	mCoreConfigGetIntValue(config, "gsDepthIn", &picture);
	if (mode == GS_DEPTH_OUT || mode == GS_DEPTH_IN) {
		sprites = mode == GS_DEPTH_OUT ? 20 : 10;
		picture = mode == GS_DEPTH_OUT ? 0 : 10;
	}
	gsDepthOut = (sprites < 0 || sprites > 20 ? GS_DEPTH_SPRITES : sprites) - 10;
	gsDepthIn = picture < 0 || picture > 10 ? GS_DEPTH_PICTURE : picture;
	if (gsDepthOut < -gsDepthIn) {
		gsDepthOut = -gsDepthIn;
	}
}
static int gsBaseOffset = 0; // the picture's, for the eye _drawTex draws
static int gsEyeMargin = 0; // columns at each side only one eye would see
// (After every ctrSetViewportSize, which takes it away.)
static void _eyeScissor(void) {
	if (gsEyeMargin) {
		C3D_SetScissor(GPU_SCISSOR_NORMAL, 0, gsEyeMargin, 240, 400 - gsEyeMargin);
	}
}
bool gsStripBaseSprites = false;
// _drawTex: skip the upscale pass (second stereo eye, see _drawFrame).
static bool gsReuseUpscale = false;
#if defined(GS_DIAGNOSTICS) || defined(GS_PERF_LOG)
// Perf investigation (read-only measurement, no behavior change): how much
// does the stereo-3D-only work actually cost per frame? gsSpriteConvMs is
// just the CPU color-conversion loop (stereoActive block below); gsStereoMs
// is the whole stereo branch (sprite texture upload + both eyes' _drawTex +
// both _drawSpriteLayer calls) measured as a single span, for comparison
// against gsDrawMs's single-eye cost when 3D is off. Both 0 when not in
// stereo. Shown on the perf overlay (see gui-runner.c) next to the existing
// fps/cpu/render/draw line -- always on, doesn't touch gsShadowDiagnosticsEnabled.
// gsFrameLimiterMs specifically needs to exist under GS_PERF_LOG alone too
// (not just GS_DIAGNOSTICS) since gui-runner.c's gsHistoryPush call always
// reads it once GS_PERF_LOG is on -- the actual measurement below (where
// this gets assigned a real value) stays GS_DIAGNOSTICS-only, so it's just
// the 0-initialized placeholder under GS_PERF_LOG alone.
float gsSpriteConvMs = 0;
float gsStereoMs = 0;
// 3D slider position of the last drawn frame (0 = 3D off), for perf_det.log.
float gsLastSlider3D = 0;
// Where the stereo draw time goes, per frame (perf_det.log averages them):
// waiting for the sprite-conversion thread, the synchronous sprite texture
// upload, and building/submitting both eyes' draws.
float gsStereoConvWaitMs = 0;
float gsStereoUploadMs = 0;
float gsStereoEyesMs = 0;
float gsFrameLimiterMs = 0;
#endif

static bool frameStarted = false;

static C3D_RenderTarget* upscaleBuffer;
static C3D_Tex upscaleBufferTex;
static bool interframeBlending = false;
static bool sgbCrop = false;

static bool core2;
int ctrThreadFallbackCore = -1;
// Old 3DS (no core 2, 268MHz): drawing every other frame by default.
static bool gsOld3DS = false;
// The New3DS speedup (804MHz + L2): only asked for on a New. A real Old
// ignores it, but Azahar in Old 3DS mode closes on ptm:sysm ConfigureNew3DSCPU.
static void _gsSetSpeedup(bool on) {
	if (!gsOld3DS) {
		osSetSpeedupEnable(on);
	}
}

static bool _initGpu(void) {
	if (!C3D_Init(C3D_DEFAULT_CMDBUF_SIZE * 4)) {
		return false;
	}

	gfxSet3D(true);

	if (gfxIsWide()) {
		topScreen = C3D_RenderTargetCreate(240, 800, GPU_RB_RGB8, 0);
		topScreenRight = C3D_RenderTargetCreate(240, 800, GPU_RB_RGB8, 0);
	} else {
		topScreen = C3D_RenderTargetCreate(240, 400, GPU_RB_RGB8, 0);
		topScreenRight = C3D_RenderTargetCreate(240, 400, GPU_RB_RGB8, 0);
	}
	bottomScreen = C3D_RenderTargetCreate(240, 320, GPU_RB_RGB8, 0);
	if (!topScreen || !topScreenRight || !bottomScreen) {
		return false;
	}

	C3D_FrameBegin(0);
	C3D_FrameDrawOn(bottomScreen);
	C3D_RenderTargetClear(bottomScreen, C3D_CLEAR_COLOR, 0, 0);
	C3D_FrameDrawOn(topScreen);
	C3D_RenderTargetClear(topScreen, C3D_CLEAR_COLOR, 0, 0);
	C3D_FrameDrawOn(topScreenRight);
	C3D_RenderTargetClear(topScreenRight, C3D_CLEAR_COLOR, 0, 0);
	C3D_RenderTargetSetOutput(topScreen, GFX_TOP, GFX_LEFT, GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGB8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8));
	C3D_RenderTargetSetOutput(topScreenRight, GFX_TOP, GFX_RIGHT, GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGB8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8));
	C3D_RenderTargetSetOutput(bottomScreen, GFX_BOTTOM, GFX_LEFT, GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGB8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8));
	C3D_FrameEnd(0);

	if (!C3D_TexInitVRAM(&upscaleBufferTex, 1024, 512, GPU_RGB8)) {
		__builtin_trap();
		return false;
	}
	upscaleBuffer = C3D_RenderTargetCreateFromTex(&upscaleBufferTex, GPU_TEXFACE_2D, 0, 0);
	if (!upscaleBuffer) {
		return false;
	}

	C3D_FrameBegin(0);
	C3D_FrameDrawOn(upscaleBuffer);
	C3D_RenderTargetClear(upscaleBuffer, C3D_CLEAR_COLOR, 0, 0);
	C3D_FrameEnd(0);

	return ctrInitGpu();
}


#ifdef GS_EXIT_TRACE
// See GS_XT (gui-runner.c): one line per step, milliseconds since boot.
void gsExitTrace(const char* what) {
	FILE* f = fopen("sdmc:/3ds/mgba/exit_trace.log", "a");
	if (f) {
		fprintf(f, "%llu %s\n", (unsigned long long) (svcGetSystemTick() / CPU_TICKS_PER_MSEC), what);
		fclose(f);
	}
}

static aptHookCookie gsExitHook;
static void _gsExitHook(APT_HookType hook, void* param) {
	UNUSED(param);
	static const char* names[] = { "apt: suspend", "apt: restore", "apt: sleep", "apt: wakeup", "apt: exit" };
	gsExitTrace((unsigned) hook < 5 ? names[hook] : "apt: other");
}
#define GS_XT(W) gsExitTrace(W)
#else
#define GS_XT(W)
#endif

static void _cleanup(void) {
	if (outputBuffer) {
		linearFree(outputBuffer);
		outputBuffer = NULL;
	}
	int s;
	for (s = 0; s < 2; ++s) {
		if (gsDisplay[s].frame) {
			linearFree(gsDisplay[s].frame);
			gsDisplay[s].frame = NULL;
		}
		if (gsDisplay[s].spriteRows) {
			linearFree(gsDisplay[s].spriteRows);
			gsDisplay[s].spriteRows = NULL;
		}
	}
	if (screenshotBuffer) {
		linearFree(screenshotBuffer);
		screenshotBuffer = NULL;
	}

	C3D_RenderTargetDelete(topScreen);
	C3D_RenderTargetDelete(topScreenRight);
	C3D_RenderTargetDelete(bottomScreen);
	C3D_RenderTargetDelete(upscaleBuffer);
	C3D_TexDelete(&upscaleBufferTex);
	C3D_TexDelete(&outputTexture[0]);
	C3D_TexDelete(&outputTexture[1]);
	GS_XT("cleanup: targets deleted");
	C3D_Fini();

	ctrDeinitGpu();

	gfxExit();
	GS_XT("cleanup: gfx done");

	// Stop the DSP before freeing the memory its queued buffers point at --
	// with the audio cushion several buffers can still be pending here.
	if (hasSound == DSP_SUPPORTED) {
		ndspChnWaveBufClear(0);
		ndspExit();
	}

	if (hasSound != NO_SOUND) {
		linearFree(audioLeft);
	}

	GS_XT("cleanup: audio done");
	if (camInitialized) {
		camExit();
	}
	ndspExit();
	ptmuExit();
	mcuHwcExit();
	GS_XT("cleanup: services done");
}

static void _map3DSKey(struct mInputMap* map, int ctrKey, int key) {
	mInputBindKey(map, _3DS_INPUT, __builtin_ctz(ctrKey), key);
}

static void _drawStart(void) {
	if (frameStarted) {
		return;
	}
	frameStarted = true;

	int screen = screenMode >= SM_PA_TOP ? GSP_SCREEN_TOP : GSP_SCREEN_BOTTOM;
	// Perf investigation: this wait falls in the gap between gsCoreMs's end
	// and gsDrawMs's start in gui-runner.c's per-frame timing, so it was
	// completely unmeasured -- real-hardware data showed frames at matching
	// measured cpu/render/draw cost but wildly different actual fps (13fps
	// to 59fps, same ~17-19ms of "known" work), meaning whatever's actually
	// gating fps lives in an untimed gap. This is the main candidate.
#if defined(GS_DIAGNOSTICS) || defined(GS_PERF_LOG)
	u64 _flT0 = svcGetSystemTick();
#endif
	if (frameLimiter) {
		u32 oldFrame = frameCounter;
		frameCounter = C3D_FrameCounter(screen);
		while (oldFrame == frameCounter) {
			gspWaitForAnyEvent();
			frameCounter = C3D_FrameCounter(screen);
		}
	} else {
		frameCounter = C3D_FrameCounter(screen);
	}
#ifdef GS_DIAGNOSTICS
	gsFrameLimiterMs = (float) ((svcGetSystemTick() - _flT0) / CPU_TICKS_PER_MSEC);
#endif
#ifdef GS_PERF_LOG
	// Parts of the frame's "dstart" in perf_det.log (gui-runner.c).
	extern uint64_t gsFtTicks[];
	u64 _fbT0 = svcGetSystemTick();
	gsFtTicks[8] += _fbT0 - _flT0; // GS_FT_LIMIT
#endif
	C3D_FrameBegin(0);
#ifdef GS_PERF_LOG
	gsFtTicks[9] += svcGetSystemTick() - _fbT0; // GS_FT_BEGIN
#endif
	ctrStartFrame();

	C3D_FrameDrawOn(bottomScreen);
	C3D_RenderTargetClear(bottomScreen, C3D_CLEAR_COLOR, 0, 0);
	C3D_FrameDrawOn(topScreen);
	C3D_RenderTargetClear(topScreen, C3D_CLEAR_COLOR, 0, 0);
	// Without this the right eye's letterbox borders keep stale pixels (e.g. from
	// an earlier stretch-fill frame) whenever stereo is on in a bordered mode.
	C3D_FrameDrawOn(topScreenRight);
	C3D_RenderTargetClear(topScreenRight, C3D_CLEAR_COLOR, 0, 0);
}

static void _drawEnd(void) {
	if (!frameStarted) {
		return;
	}
	ctrEndFrame();
	C3D_RenderTargetSetOutput(topScreen, GFX_TOP, GFX_LEFT, GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGB8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8));
	C3D_RenderTargetSetOutput(bottomScreen, GFX_BOTTOM, GFX_LEFT, GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGB8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8));
	C3D_FrameEnd(0);
	frameStarted = false;
}

static int _batteryState(void) {
	u8 charge;
	u8 adapter;
	PTMU_GetBatteryChargeState(&adapter);

	int state = 0;
	if (R_SUCCEEDED(MCUHWC_GetBatteryLevel(&charge))) {
		charge |= BATTERY_PERCENTAGE_VALID;
	} else {
		PTMU_GetBatteryLevel(&charge);
		if (charge > 0) {
			--charge;
		}
	}
	if (adapter) {
		state |= BATTERY_CHARGING;
	}
	return state | charge;
}

static void _guiPrepare(void) {
	C3D_FrameDrawOn(bottomScreen);
	ctrSetViewportSize(320, 240, true);
}

static void _guiFinish(void) {
	ctrFlushBatch();
}

static void _resetCamera(struct m3DSImageSource* imageSource) {
	if (!imageSource->cam) {
		return;
	}
	CAMU_SetSize(imageSource->cam, SIZE_QCIF, CONTEXT_A);
	CAMU_SetOutputFormat(imageSource->cam, OUTPUT_RGB_565, CONTEXT_A);
	CAMU_SetFrameRate(imageSource->cam, FRAME_RATE_30);
	CAMU_FlipImage(imageSource->cam, FLIP_NONE, CONTEXT_A);

	CAMU_SetNoiseFilter(imageSource->cam, true);
	CAMU_SetAutoExposure(imageSource->cam, false);
	CAMU_SetAutoWhiteBalance(imageSource->cam, false);
}

static void _setup(struct mGUIRunner* runner) {
	if (core2) {
		mCoreConfigSetDefaultIntValue(&runner->config, "threadedVideo", 1);
		mCoreConfigSetDefaultIntValue(&runner->config, "threadedVideo.flushScanline", 0);
		mCoreLoadForeignConfig(runner->core, &runner->config);
	}
	mCoreConfigSetDefaultIntValue(&runner->config, "fpsCounter", 1);
	if (gsOld3DS) {
		// The renderer (on core 1 there) took longer than the emulation:
		// with every other frame drawn the game runs nearer full speed.
		// Configure > Frameskip changes it.
		mCoreConfigSetDefaultIntValue(&runner->config, "frameskip", 1);
		// ... or, by default, only while the game falls behind (gui-runner.c).
		mCoreConfigSetDefaultIntValue(&runner->config, "gsAutoFrameskip", 1);
	}

	runner->core->setPeripheral(runner->core, mPERIPH_ROTATION, &rotation.d);
	runner->core->setPeripheral(runner->core, mPERIPH_IMAGE_SOURCE, &camera.d);
	if (hasSound != NO_SOUND) {
		runner->core->setAVStream(runner->core, &stream);
	}

	_map3DSKey(&runner->core->inputMap, KEY_A, GBA_KEY_A);
	_map3DSKey(&runner->core->inputMap, KEY_B, GBA_KEY_B);
	_map3DSKey(&runner->core->inputMap, KEY_START, GBA_KEY_START);
	_map3DSKey(&runner->core->inputMap, KEY_SELECT, GBA_KEY_SELECT);
	_map3DSKey(&runner->core->inputMap, KEY_UP, GBA_KEY_UP);
	_map3DSKey(&runner->core->inputMap, KEY_DOWN, GBA_KEY_DOWN);
	_map3DSKey(&runner->core->inputMap, KEY_LEFT, GBA_KEY_LEFT);
	_map3DSKey(&runner->core->inputMap, KEY_RIGHT, GBA_KEY_RIGHT);
	_map3DSKey(&runner->core->inputMap, KEY_L, GBA_KEY_L);
	_map3DSKey(&runner->core->inputMap, KEY_R, GBA_KEY_R);

	memset(outputBuffer, 0, GBA_OUTPUT_STRIDE * 224 * sizeof(mColor));
	runner->core->setVideoBuffer(runner->core, outputBuffer, GBA_OUTPUT_STRIDE);
	// Wide view (extending BG rendering past the normal screen edge) is kept
	// disabled and hidden from the menu for now: it caused screen-adaptation
	// issues when combined with the AF/SF stereo paths. The underlying
	// support (GBA_VIDEO_WIDE_MARGIN, core.c's wideView option, etc.) is left
	// in place in case this gets revisited later for a wide-map-view feature.
	mCoreConfigSetIntValue(&runner->config, "wideView", 0);
	runner->core->reloadConfigOption(runner->core, "wideView", &runner->config);

	unsigned mode;
	if (mCoreConfigGetUIntValue(&runner->config, "screenMode", &mode) && mode < SM_MAX) {
		screenMode = mode;
	}
	if (mCoreConfigGetUIntValue(&runner->config, "filterMode", &mode) && mode < FM_MAX) {
		filterMode = mode;
		if (filterMode == FM_NEAREST) {
			C3D_TexSetFilter(&upscaleBufferTex, GPU_NEAREST, GPU_NEAREST);
		} else {
			C3D_TexSetFilter(&upscaleBufferTex, GPU_LINEAR, GPU_LINEAR);
		}
	}
	if (mCoreConfigGetUIntValue(&runner->config, "darkenMode", &mode) && mode < DM_MAX) {
		darkenMode = mode;
	}
	frameLimiter = true;

	runner->core->setAudioBufferSize(runner->core, AUDIO_SAMPLES);
}

static void _gsFormSetup(struct GBA* gba);

static void _gameLoaded(struct mGUIRunner* runner) {
	switch (runner->core->platform(runner->core)) {
#ifdef M_CORE_GBA
		// TODO: Move these to callbacks
	case mPLATFORM_GBA:
		if (((struct GBA*) runner->core->board)->memory.hw.devices & HW_TILT) {
			HIDUSER_EnableAccelerometer();
		}
		if (((struct GBA*) runner->core->board)->memory.hw.devices & HW_GYRO) {
			HIDUSER_EnableGyroscope();
		}
		break;
#endif
#ifdef M_CORE_GB
	case mPLATFORM_GB:
		if (((struct GB*) runner->core->board)->memory.mbcType == GB_MBC7) {
			HIDUSER_EnableAccelerometer();
		}
		break;
#endif
	default:
		break;
	}
	_gsSetSpeedup(true);
	gsSpeedupRequested = true;

	if (hasSound != NO_SOUND) {
		audioPos = 0;
	}
	if (hasSound == DSP_SUPPORTED) {
		unsigned sampleRate = runner->core->audioSampleRate(runner->core);
		if (!sampleRate) {
			sampleRate = 32768;
		}
		fpsRatio = mCoreCalculateFramerateRatio(runner->core, 16756991. / 280095.);
		_setAudioBaseRate(sampleRate);
		// Size of the audioLeft allocation; AUDIO_SAMPLE_BUFFER is twice that.
		memset(audioLeft, 0, AUDIO_SAMPLES * DSP_BUFFERS * 2 * sizeof(int16_t));
	}
	unsigned mode;
	if (mCoreConfigGetUIntValue(&runner->config, "screenMode", &mode) && mode < SM_MAX) {
		screenMode = mode;
	}
	if (mCoreConfigGetUIntValue(&runner->config, "filterMode", &mode) && mode < FM_MAX) {
		filterMode = mode;
		if (filterMode == FM_NEAREST) {
			C3D_TexSetFilter(&upscaleBufferTex, GPU_NEAREST, GPU_NEAREST);
		} else {
			C3D_TexSetFilter(&upscaleBufferTex, GPU_LINEAR, GPU_LINEAR);
		}
	}
	if (mCoreConfigGetUIntValue(&runner->config, "darkenMode", &mode) && mode < DM_MAX) {
		darkenMode = mode;
	}
#ifdef M_CORE_GBA
	// GBA LCD color correction: rebuild the palette LUT only when the level
	// changes, then re-convert every palette entry through it (the game
	// itself may not rewrite them for a long time).
	if (runner->core->platform(runner->core) == mPLATFORM_GBA) {
		static int gsColorLevel = -1;
		unsigned level = 0;
		mCoreConfigGetUIntValue(&runner->config, "gsColorCorrection", &level);
		if ((int) level != gsColorLevel) {
			extern void gsSetColorCorrection(int level);
			gsColorLevel = level;
			gsSetColorCorrection(level);
			struct GBA* gba = runner->core->board;
			struct GBAVideoRenderer* renderer = gba->video.renderer;
			int i;
			for (i = 0; i < GBA_SIZE_PALETTE_RAM / 2; ++i) {
				renderer->writePalette(renderer, i << 1, gba->video.palette[i]);
			}
		}
	}
#endif
	int minimap = 1;
	mCoreConfigGetIntValue(&runner->config, "gsMinimap", &minimap);
	gsMinimapEnabled = minimap;
	gsEncMode = 0;
	mCoreConfigGetIntValue(&runner->config, "gsEncounters", &gsEncMode);
	gsEncMode &= 3;
	gsEncTracking = false;
	// Battle rewards (arm.c gsRewardSetHalves): x1, x1.5, x2, x3, x4.
	gsRewardMode = 0;
	mCoreConfigGetIntValue(&runner->config, "gsRewards", &gsRewardMode);
	if (gsRewardMode < 0 || gsRewardMode > 4) {
		gsRewardMode = 0;
	}
	_gsRewardApply();
	int switches = 0;
	mCoreConfigGetIntValue(&runner->config, "gsSwitches", &switches);
	gsEncLabelsShown = switches != 1;
	int extras = 0;
	mCoreConfigGetIntValue(&runner->config, "gsExtras", &extras);
	gsExtrasOn = extras == 1;
	_gsDepthSetup(&runner->config);
	int minimapSprites = 1;
	mCoreConfigGetIntValue(&runner->config, "gsMinimapSprites", &minimapSprites);
	gsMinimapGameLoaded(runner->core, minimapSprites);
	// Dialog boxes (Golden Sun only): 1 = no background, the window fill
	// and its bevel (BG0 palette 15, indices 4-10) see-through; 2 = text
	// only, the whole window (border too) see-through; 3 = semi-transparent,
	// the fill and bevel mixed half and half with the scene.
	int dialogStyle = 0;
	mCoreConfigGetIntValue(&runner->config, "gsDialogStyle", &dialogStyle);
	gsDialogHideStyle = 0;
	gsDialogBlendStyle = 0;
	gsIsGoldenSun = false;
	gsUiGame.on = false;
	if (runner->core->platform(runner->core) == mPLATFORM_GBA) {
		struct mGameInfo info;
		memset(&info, 0, sizeof(info));
		runner->core->getGameInfo(runner->core, &info);
		const struct GBA* gba = runner->core->board;
		gsIsGoldenSun = gsRomGameOf(info.code, gba->memory.romSize) != GS_GAME_OTHER;
		gsUiEnglish = info.code[3] == 'E';
		if (gsIsGoldenSun) {
			gsDialogHideStyle = dialogStyle == 1 ? 0x07F0 : dialogStyle == 2 ? 0xFFFE : 0;
			gsDialogBlendStyle = dialogStyle == 3 ? 0x07F0 : 0;
		}
		_gsXferSetup(info.code, gba->memory.romSize);
		gsEncCounter = gsIsGoldenSun ? 0x478 : 0;
		gsUiGame.on = gsIsGoldenSun;
		gsUiGame.menu = 0x30172;
		gsUiGame.phase = 0x30003;
		gsUiGame.mapId = 0x408;
		gsUiGame.mapCnt = 0x0682;
		if (gsRomIsGs2(info.code, gba->memory.romSize)) {
			gsEncCounter = 0x498;
			gsUiGame.on = true;
			// La Edad Perdida's menu flag: 1 while the field menu bar or one
			// of its pages is up, in towns and on the world map alike (found
			// from dumps of a recorded route, 2026-11-29). 0x02030F02, used
			// before, is in the camera / layer data: right on the world map
			// by chance, 0 under the bar in towns (its HP box then passed for
			// a dialog and lost its frame with dialog boxes hidden).
			gsUiGame.menu = 0x3015A;
			gsUiGame.phase = 0x30003; // the same as Golden Sun's (2 commands, 1 actions)
			gsUiGame.mapId = 0x420;
			gsUiGame.mapCnt = 0x8682;
			gsDialogHideStyle = dialogStyle == 1 ? 0x07F0 : dialogStyle == 2 ? 0xFFFE : 0;
			gsDialogBlendStyle = dialogStyle == 3 ? 0x07F0 : 0;
		}
	} else {
		_gsXferSetup("\0\0\0", 0);
		gsEncCounter = 0;
	}
	gsFrameReq.dialogHide = 0;
	gsFrameReq.dialogBlend = 0;
	gsUiFieldStyle = 0;
	mCoreConfigGetIntValue(&runner->config, "gsUiField", &gsUiFieldStyle);
	gsUiBattleStyle = 0;
	mCoreConfigGetIntValue(&runner->config, "gsUiBattle", &gsUiBattleStyle);
	// Battle effects in 3D: 0 off (characters float over every effect), 2 the
	// effect layers float whole (video-software.c gsFx3dMode). The old 1
	// ("Effects over characters") was dropped; a saved 1 reads as off.
	{
		extern int gsFx3dMode;
		int fx3d = 0;
		mCoreConfigGetIntValue(&runner->config, "gsFx3d", &fx3d);
		gsFx3dMode = fx3d == 2 ? 2 : 0;
		// Battle letterbox: 0 as the game draws it, 1 the battle background
		// over the whole screen (video-software.c gsBattleFullBg).
		extern bool gsBattleFullBg;
		int fill = 0;
		mCoreConfigGetIntValue(&runner->config, "gsBattleFill", &fill);
		gsBattleFullBg = fill == 1;
		int leader = 0;
		mCoreConfigGetIntValue(&runner->config, "gsLeaderSprite", &leader);
		gsLeaderSprite = leader == 1 || leader == 2;
		gsLeaderIsaacSpecial = leader == 2;
		_gsLeaderSetup(runner);
		_gsFormSetup(runner->core->board);
	}
	{
		extern bool gsAutoFrameskip;
		extern bool gsUiRowCacheField;
		gsUiRowCacheField = gsOld3DS;
#ifdef GS_PERF_LOG
		// jit.on: the Thumb recompiler (gs_jit.c), while it is tested.
		{
			extern bool gsJitEnabled;
			FILE* jit = fopen("sdmc:/3ds/mgba/jit.on", "r");
			gsJitEnabled = jit != NULL;
			if (jit) {
				fclose(jit);
			}
			extern uint32_t gsJitMask;
			extern void gsJitReset(void);
			uint32_t mask = ~0u;
			FILE* jm = fopen("sdmc:/3ds/mgba/jitmask.on", "r");
			if (jm) {
				unsigned v;
				if (fscanf(jm, "%x", &v) == 1) {
					mask = v;
				}
				fclose(jm);
			}
			if (mask != gsJitMask) {
				gsJitMask = mask;
				gsJitReset();
			}
			// jithot.on: visits before a block is translated (decimal).
			extern unsigned gsJitHot;
			unsigned hot = 8;
			FILE* jh = fopen("sdmc:/3ds/mgba/jithot.on", "r");
			if (jh) {
				unsigned v;
				if (fscanf(jh, "%u", &v) == 1 && v >= 1 && v < 60000) {
					hot = v;
				}
				fclose(jh);
			}
			gsJitHot = hot;
		}
		// uicache.on: the same on a New (tests in Azahar, with uiverify.on).
		FILE* uiCache = fopen("sdmc:/3ds/mgba/uicache.on", "r");
		if (uiCache) {
			gsUiRowCacheField = true;
			fclose(uiCache);
		}
#endif
		int autoSkip = 0;
		mCoreConfigGetIntValue(&runner->config, "gsAutoFrameskip", &autoSkip);
		gsAutoFrameskip = autoSkip == 1;
	}
	{
		int slowAudio = 0;
		mCoreConfigGetIntValue(&runner->config, "gsSlowAudio", &slowAudio);
		gsSlowAudio = slowAudio >= 0 && slowAudio <= 2 ? slowAudio : 0;
		// (Back from a menu: the speed is measured afresh.)
		gsAudioLastPost = 0;
	}
	gsFrameReq.split = false;
	gsFrameReq.gameRam = NULL;
	gsFrameReq.layout = 0;
	if (mCoreConfigGetUIntValue(&runner->config, "camera", &mode)) {
		switch (mode) {
		case 0:
		default:
			mode = SELECT_NONE;
			break;
		case 1:
			mode = SELECT_IN1;
			break;
		case 2:
			mode = SELECT_OUT1;
			break;
		}
		if (mode != camera.cam) {
			camera.cam = mode;
			if (camera.buffer) {
				if (!camInitialized) {
					camInit();
					camInitialized = true;
				}
				_resetCamera(&camera);
				CAMU_Activate(camera.cam);
			}
		}
	}

	int fakeBool;
	if (mCoreConfigGetIntValue(&runner->config, "interframeBlending", &fakeBool)) {
		interframeBlending = fakeBool;
	}

	if (mCoreConfigGetIntValue(&runner->config, "sgb.borderCrop", &fakeBool)) {
		sgbCrop = fakeBool;
	}
}

static void _gameUnloaded(struct mGUIRunner* runner) {
	_gsSetSpeedup(false);
	gsSpeedupRequested = false;
	gsXferReveal = -1;
	gsXferButton = false;
	frameLimiter = true;

	switch (runner->core->platform(runner->core)) {
#ifdef M_CORE_GBA
		// TODO: Move these to callbacks
	case mPLATFORM_GBA:
		if (((struct GBA*) runner->core->board)->memory.hw.devices & HW_TILT) {
			HIDUSER_DisableAccelerometer();
		}
		if (((struct GBA*) runner->core->board)->memory.hw.devices & HW_GYRO) {
			HIDUSER_DisableGyroscope();
		}
		break;
#endif
#ifdef M_CORE_GB
	case mPLATFORM_GB:
		if (((struct GB*) runner->core->board)->memory.mbcType == GB_MBC7) {
			HIDUSER_DisableAccelerometer();
		}
		break;
#endif
	default:
		break;
	}
}

// Binds the texture and sets the color / combiner for the frame or, on mGBA's
// menus (faded), their darkened backdrop.
static u32 _setupTexFor(C3D_Tex* t, bool faded) {
	ctrActivateTexture(t);
	u32 color;
	if (!faded) {
		color = 0xFFFFFFFF;
		switch (darkenMode) {
		case DM_NATIVE:
		case DM_MAX:
			break;
		case DM_MULT_SCALE_BIAS:
			ctrTextureBias(0x070707);
			// Fall through
		case DM_MULT_SCALE:
			color = 0xFF707070;
			// Fall through
		case DM_MULT:
			ctrTextureMultiply();
			break;
		}
	} else {
		color = 0xFF484848;
		switch (darkenMode) {
		case DM_NATIVE:
		case DM_MAX:
			break;
		case DM_MULT_SCALE_BIAS:
			ctrTextureBias(0x030303);
			// Fall through
		case DM_MULT_SCALE:
			color = 0xFF303030;
			// Fall through
		case DM_MULT:
			ctrTextureMultiply();
			break;
		}

	}
	return color;
}

static u32 _setupTex(int out, bool faded) {
	return _setupTexFor(&outputTexture[out], faded);
}

static void _drawTex(struct mCore* core, bool faded, bool both) {
	unsigned screen_w, screen_h;
	bool isWide = screenMode >= SM_PA_TOP && gfxIsWide();

	if (filterMode < FM_LINEAR_1x || filterMode > FM_LINEAR_3x) {
		// Out-of-range filtering modes are not supported
		filterMode = FM_LINEAR_3x;
	}
	int mult = 1 + filterMode - FM_LINEAR_1x;

	switch (screenMode) {
	case SM_PA_BOTTOM:
		C3D_FrameDrawOn(bottomScreen);
		screen_w = 320;
		screen_h = 240;
		break;
	case SM_PA_TOP:
		C3D_FrameDrawOn(gsCurrentEyeTarget ? gsCurrentEyeTarget : topScreen);
		screen_w = isWide ? 800 : 400;
		screen_h = 240;
		break;
	default:
		C3D_FrameDrawOn(upscaleBuffer);
		// PICA200 erratum: if viewport X coord exceeds 1023, entire polygon
		// is not rendered. If viewport Y coord exceeds 1016, GPU hangs.
		// This can not be mitigated by scissor testing.
		// C3D_FrameDrawOn sets the viewport dims to the texture's dims,
		// thus we must re-set the viewport ourselves.
		screen_w = 256 * mult;
		screen_h = 256 * mult;
		break;
	}
	int wide = isWide ? 2 : 1;

	unsigned corew, coreh;
	core->currentVideoSize(core, &corew, &coreh);

	int w = corew;
	int h = coreh;
#ifdef M_CORE_GB
	if (sgbCrop && w == 256 && h == 224) {
		w = GB_VIDEO_HORIZONTAL_PIXELS;
		h = GB_VIDEO_VERTICAL_PIXELS;
	}
#endif
	int aspectw = w;
	int aspecth = h;
	int gcd = reduceFraction(&aspecth, &aspectw);
	int x = 0;
	int y = 0;

	switch (screenMode) {
	case SM_PA_TOP:
	case SM_PA_BOTTOM:
		w = corew * wide;
		h = coreh;
		x = (screen_w - w) / 2 + gsBaseOffset;
		y = (screen_h - h) / 2;
		ctrSetViewportSize(screen_w, screen_h, true);
		_eyeScissor();
		break;
	case SM_AF_TOP:
	case SM_AF_BOTTOM:
	case SM_SF_TOP:
	case SM_SF_BOTTOM:
	default: {
		w = corew * mult;
		h = coreh * mult;
		ctrSetViewportSize(screen_w, screen_h, false);
		break;
	}
	}

	// The second stereo eye reuses the upscale pass the first eye just drew:
	// upscaleBuffer is only sampled as a texture below, so re-rendering the
	// identical 768x768 frame into it again is wasted GPU fill.
	if (!(gsReuseUpscale && screenMode != SM_PA_TOP && screenMode != SM_PA_BOTTOM)) {
		uint32_t color = _setupTex(activeOutputTexture, faded);
		ctrAddRectEx(color, x, y, w, h, 0, 0, corew, coreh, 0);
		if (both) {
			color = _setupTex(activeOutputTexture ^ 1, faded);
			ctrAddRectEx(color & 0x7FFFFFFF, x, y, w, h, 0, 0, corew, coreh, 0);
		}
		ctrFlushBatch();
	}

	int innerw = corew;
	int innerh = coreh;
	corew = w;
	coreh = h;
	screen_h = 240;
	if (screenMode < SM_PA_TOP) {
		C3D_FrameDrawOn(bottomScreen);
		screen_w = 320;
	} else {
		C3D_FrameDrawOn(gsCurrentEyeTarget ? gsCurrentEyeTarget : topScreen);
		screen_w = isWide ? 800 : 400;
	}
	ctrSetViewportSize(screen_w, screen_h, true);

	float afw, afh;
	switch (screenMode) {
	default:
		return;
	case SM_AF_TOP:
	case SM_AF_BOTTOM:
		afw = screen_w / (float) aspectw;
		afh = screen_h / (float) aspecth;
		innerw *= wide;
		if (afw * aspecth > screen_h) {
			w = innerw * afh / gcd;
			h = innerh * afh / gcd;
		} else {
			h = innerh * afw / gcd;
			w = innerw * afw / gcd;
		}
		break;
	case SM_SF_TOP:
	case SM_SF_BOTTOM:
		w = screen_w;
		h = screen_h;
		break;
	}

	x = (screen_w - w) / 2 + gsBaseOffset;
	y = (screen_h - h) / 2;
	_eyeScissor();
	ctrActivateTexture(&upscaleBufferTex);
	ctrAddRectEx(0xFFFFFFFF, x, y, w, h, 0, 0, corew, coreh, 0);
	ctrFlushBatch();
}

// Visible sprites of the scene (priority 1-3: people, objects), from OAM.
static int _sceneSprites(struct GBA* gba) {
	const uint16_t* oam = gba->video.oam.raw;
	int n = 0;
	int k;
	for (k = 0; k < 128; ++k) {
		uint16_t a0 = oam[k * 4];
		uint16_t a1 = oam[k * 4 + 1];
		uint16_t a2 = oam[k * 4 + 2];
		if ((a0 & 0x300) == 0x200 || (a0 >> 14) == 3 || !((a2 >> 10) & 3)) {
			continue;
		}
		int x = a1 & 0x1FF;
		int y = a0 & 0xFF;
		n += (x < 240 || x >= 448) && (y < 160 || y >= 192);
	}
	return n;
}

// How many of the visible 8x8 cells in tile rows [ty0, ty1) BG0 covers
// (non-zero tile), counting no further than `limit`.
static int _bg0Covered(struct GBA* gba, int ty0, int ty1, int limit) {
	const uint16_t* io = gba->memory.io;
	const uint8_t* vram = (const uint8_t*) gba->video.vram;
	uint32_t screenBase = ((io[4] >> 8) & 0x1F) * 0x800;
	int hofs = io[8] & 0x1FF;
	int vofs = io[9] & 0x1FF;
	int covered = 0;
	int tx, ty;
	for (ty = ty0; ty < ty1 && covered <= limit; ++ty) {
		for (tx = 0; tx < 30; ++tx) {
			uint32_t a = screenBase + ((((ty * 8 + vofs) >> 3) & 31) * 32 + (((tx * 8 + hofs) >> 3) & 31)) * 2;
			covered += ((vram[a] | (vram[a + 1] << 8)) & 0x3FF) != 0;
		}
	}
	return covered;
}

// The title screen is one picture on BG2 (sky, mountain and logo alike), so
// its logo stayed flat in 3D. Recognized by its screen entries
// (gs-title.h), the logo's pixels move from the frame to the sprite layer,
// which floats, and the frame gets the picture next to each run (the
// nearer end on the same line) behind them: the eyes see a little of it at
// the logo's sides.
// La Edad Perdida's title is built the same way: its own hash and spans.
static const uint8_t (*gsTitleSpansNow)[3] = gsTitleSpans;
static int gsTitleSpanCount = GS_TITLE_SPANS;

static bool _gsTitleScreen(struct GBA* gba) {
	const uint16_t* io = gba->memory.io;
	if ((io[0] & 0x0407) != 0x0400 || io[6] != 0x0681 || (io[0x18 >> 1] & 0x1FF) || (io[0x1A >> 1] & 0x1FF)) {
		return false;
	}
	const uint16_t* map = (const uint16_t*) ((const uint8_t*) gba->video.vram + 0x3000);
	uint32_t h = 2166136261u;
	int i;
	for (i = 0; i < 32 * 20; ++i) {
		h = (h ^ map[i]) * 16777619u;
	}
	if (h == GS_TITLE_MAP_HASH) {
		gsTitleSpansNow = gsTitleSpans;
		gsTitleSpanCount = GS_TITLE_SPANS;
		return true;
	}
	if (h == GS2_TITLE_MAP_HASH) {
		// Its name entry keeps the title picture on BG2 behind the keyboard's
		// windows (BG0, empty on the title itself): the logo's area cut the
		// keyboard up there.
		const uint16_t* bg0 = (const uint16_t*) ((const uint8_t*) gba->video.vram + ((io[4] >> 8) & 0x1F) * 0x800);
		for (i = 0; i < 32 * 20; ++i) {
			if (bg0[i] & 0x3FF) {
				return false;
			}
		}
		gsTitleSpansNow = gsUiEnglish ? gs2TitleSpansEn : gs2TitleSpans;
		gsTitleSpanCount = gsUiEnglish ? GS2_TITLE_SPANS_EN : GS2_TITLE_SPANS;
		return true;
	}
#ifdef GS_PERF_LOG
	// A title-like screen of an unknown game version: its picture (VRAM,
	// palette, I/O) once a second, for new hashes and logo spans.
	static uint32_t lastHash;
	static int seen;
	if (gsIsGoldenSun || gsUiGame.on) {
		if (h != lastHash) {
			lastHash = h;
			seen = 0;
		}
		if (++seen == 60) {
			char path[64];
			snprintf(path, sizeof(path), "sdmc:/3ds/mgba/title_%08X.bin", (unsigned) h);
			FILE* f = fopen(path, "wb");
			if (f) {
				fwrite(gba->video.vram, 1, 0x18000, f);
				fwrite(gba->video.palette, 1, 0x400, f);
				fwrite(gba->memory.io, 1, 0x400, f);
				fclose(f);
			}
		}
	}
#endif
	return false;
}

// The start menu after the title's Start (both games): mode 0 with BG2 on,
// BG2CNT 0x0681 like the title, no scroll; the title itself is told apart by
// _gsTitleScreen.
static bool _gsStartMenu(struct GBA* gba) {
	const uint16_t* io = gba->memory.io;
	return (io[0] & 0x0407) == 0x0400 && io[6] == 0x0681 && !(io[0x18 >> 1] & 0x1FF) && !(io[0x1A >> 1] & 0x1FF);
}

// Works on copies of the frame and the sprite layer (the renderer's slots
// keep unchanged rows from frame to frame, so edits there would stick: the
// logo stayed as it was in the title's white flash).
static mColor* gsTitleFrame = NULL;
static uint16_t* gsTitleSprites = NULL;

static bool _gsTitleCopy(mColor** frame, uint16_t** spriteRows) {
	if (!gsTitleFrame) {
		gsTitleFrame = linearMemAlign(GBA_OUTPUT_STRIDE * GBA_VIDEO_VERTICAL_PIXELS * sizeof(mColor), 0x80);
		gsTitleSprites = linearMemAlign(256 * GBA_VIDEO_VERTICAL_PIXELS * sizeof(uint16_t), 0x80);
		if (!gsTitleFrame || !gsTitleSprites) {
			return false;
		}
	}
	memcpy(gsTitleFrame, *frame, GBA_OUTPUT_STRIDE * GBA_VIDEO_VERTICAL_PIXELS * sizeof(mColor));
	memcpy(gsTitleSprites, *spriteRows, 256 * GBA_VIDEO_VERTICAL_PIXELS * sizeof(uint16_t));
	*frame = gsTitleFrame;
	*spriteRows = gsTitleSprites;
	return true;
}

// Our mark on the titles: the "TM" (GS1: under the medallion's right side,
// x 209-228, y 114-124; La Edad Perdida: right of "SUN", x 214-233, y 41-51,
// both in the BG2 picture) becomes "3D" in the same style, white
// letters with a dark outline. Its two colours are the TM's own brightest and
// darkest pixels, so it follows the title's fades. The TM's box is first
// filled from the sky at its left and right ends, row by row; with the
// sprites split the letters go to the sprite layer and float with the logo.
#define GS_MARK_W 19
#define GS_MARK_H 11
static const char* const gsMark3D[GS_MARK_H] = {
	"                   ",
	" #######   ######  ",
	" #######   ####### ",
	"      ##   ##   ## ",
	"      ##   ##   ## ",
	"  ######   ##   ## ",
	"      ##   ##   ## ",
	"      ##   ##   ## ",
	" #######   ####### ",
	" #######   ######  ",
	"                   ",
};

static inline int _gsLuma565(mColor c) {
	return ((c >> 11) & 0x1F) * 2 + ((c >> 5) & 0x3F) * 2 + (c & 0x1F);
}

static inline mColor _gsMix565(mColor a, mColor b, int t, int n) {
	int r = (((a >> 11) & 0x1F) * (n - t) + ((b >> 11) & 0x1F) * t) / n;
	int g = (((a >> 5) & 0x3F) * (n - t) + ((b >> 5) & 0x3F) * t) / n;
	int bl = ((a & 0x1F) * (n - t) + (b & 0x1F) * t) / n;
	return (mColor) ((r << 11) | (g << 5) | bl);
}

static void _gsTitleMark(mColor* frame, uint16_t* spriteRows, bool split, int mx, int my) {
	// The box erased, with a pixel of margin all round.
	const int x0 = mx - 2, x1 = mx + 21, y0 = my - 2, y1 = my + GS_MARK_H + 1;
	mColor white = 0, dark = 0;
	int lw = -1, ld = 1 << 20;
	int x, y;
	for (y = my; y < my + GS_MARK_H; ++y) {
		for (x = mx; x < mx + 20; ++x) {
			mColor c = frame[y * GBA_OUTPUT_STRIDE + x];
			int l = _gsLuma565(c);
			if (l > lw) {
				lw = l;
				white = c;
			}
			if (l < ld) {
				ld = l;
				dark = c;
			}
		}
	}
	for (y = y0; y <= y1; ++y) {
		mColor* row = &frame[y * GBA_OUTPUT_STRIDE];
		mColor left = row[x0 - 1], right = row[x1 + 1];
		for (x = x0; x <= x1; ++x) {
			row[x] = _gsMix565(left, right, x - x0 + 1, x1 - x0 + 2);
		}
	}
	// Letters, then their outline (the 8 neighbours of a letter pixel).
	for (y = 0; y < GS_MARK_H; ++y) {
		for (x = 0; x < GS_MARK_W; ++x) {
			bool on = gsMark3D[y][x] == '#';
			bool edge = false;
			if (!on) {
				int dy, dx;
				for (dy = -1; dy <= 1 && !edge; ++dy) {
					for (dx = -1; dx <= 1; ++dx) {
						int yy = y + dy, xx = x + dx;
						if (yy >= 0 && yy < GS_MARK_H && xx >= 0 && xx < GS_MARK_W && gsMark3D[yy][xx] == '#') {
							edge = true;
							break;
						}
					}
				}
			}
			if (!on && !edge) {
				continue;
			}
			mColor c = on ? white : dark;
			int fx = mx + x, fy = my + y;
			if (split) {
				spriteRows[fy * 256 + fx] = (uint16_t) ((c & 0xF800) | (c & 0x07C0) | ((c & 0x1F) << 1) | 1);
			} else {
				frame[fy * GBA_OUTPUT_STRIDE + fx] = c;
			}
		}
	}
}

static bool _gsTitleLift(mColor* frame, uint16_t* spriteRows) {
	mColor* gsTitleFrame = frame;
	uint16_t* gsTitleSprites = spriteRows;
	int k;
	for (k = 0; k < gsTitleSpanCount; ++k) {
		int y = gsTitleSpansNow[k][0];
		int x0 = gsTitleSpansNow[k][1];
		int x1 = gsTitleSpansNow[k][2];
		mColor* row = &gsTitleFrame[y * GBA_OUTPUT_STRIDE];
		uint16_t* sprites = &gsTitleSprites[y * 256];
		mColor left = x0 > 0 ? row[x0 - 1] : row[x1 < 240 ? x1 : 0];
		mColor right = x1 < 240 ? row[x1] : left;
		int x;
		for (x = x0; x < x1; ++x) {
			if (!(sprites[x] & 1)) {
				uint16_t c = row[x];
				sprites[x] = (uint16_t) ((c & 0xF800) | (c & 0x07C0) | ((c & 0x1F) << 1) | 1);
			}
			row[x] = x - x0 < x1 - x ? left : right;
		}
	}
	return true;
}

// Battle and world map music chosen by touch. The Lost Age's ROM also carries Golden Sun's themes, not the other
// way round. Both games' sound driver is m4a:
// the song table and the music player's structures are at the addresses
// GSRecomp's notes give, the same in the Spanish and English ROMs. A theme is
// started as the driver's own MPlayStart does, between frames, only while the
// player isn't being worked on (its ident word); whatever
// theme of a list the game starts gives way to the one chosen in that list.
// (Golden Sun's table: 0xFEE84 in Spain, 0xFC684 in English and Reloaded.)
// The field lists have the songs the games' tables of maps (in the Spanish
// ROMs 0x080A2B48 and 0x080F8088) give to towns and dungeons too.
static uint32_t gsBgmTable = 0;
static uint32_t gsBgmPlayer = 0; // in EWRAM
#define GS_BGM_ZERO 0x8000 // song 0 itself, not "la del juego"
struct GsBgmSong {
	uint16_t song;
	const char* name;
};
static const struct GsBgmSong gsBgmBattle[] = {
	{ 0, "la del juego" }, { 49, "Jenna / Nadia" }, { 50, "Felix" }, { 51, "Sin adeptos" }, { 52, "Jefe" }, { 53, "Dragones" },
	{ 54, "Doom Dragon" }, { 55, "Vs. (cable)" }, { 56, "Barco" }, { 57, "Agatio y Karst" }, { 76, "Colosso" }, { 750, "Isaac / Hans" },
	{ 751, "Saturos" }, { 752, "Jefe (GS1)" }, { 753, "Saturos y Menardi" }, { 754, "Dragon Fusion" },
};
static const struct GsBgmSong gsBgmMap[] = {
	{ 0, "la del juego" }, { 42, "Mapa (GS2)" }, { 43, "Mapa (GS2, 2)" }, { 41, "Barco (GS2)" }, { 742, "Mapa (GS1)" }, { 741, "Mar de Karagol (GS1)" },
	{ 4, "Daila" }, { 13, "Madra" }, { 2, "Alhafra" }, { 5, "Garoh" }, { 10, "Kibombo" }, { 11, "Rituales" }, { 3, "Champa" },
	{ 15, "Islas Apojii" }, { 16, "Yallam" }, { 14, "Islas" }, { 7, "Izumo" }, { 6, "Fiesta de Izumo" }, { 12, "Lemuria" },
	{ 37, "Aldea de chamanes" }, { 62, "Prox" }, { 65, "Mar del Tiempo" },
	{ 9, "Templo Kandoreano" }, { 23, "Cavernas" }, { 22, "Catacumbas de Madra" }, { 20, "Roca de aire" }, { 21, "Roca de agua" },
	{ 24, "Roca Gaia" }, { 25, "Estatua de Gabomba" }, { 30, "Pantano Taopo" }, { 31, "Ruinas de Ankohl" }, { 29, "Torre de Tundaria" },
	{ 26, "Faro de Jupiter" }, { 27, "Roca de magma" }, { 28, "Faro de Marte" },
	{ 700, "Aldea (GS1)" }, { 701, "Pueblo (GS1)" }, { 702, "Pueblo inquieto (GS1)" }, { 726, "Aldea remota (GS1)" }, { 706, "Puerto (GS1)" },
	{ 710, "Tolbi (GS1)" }, { 703, "Palacio (GS1)" }, { 705, "Templo (GS1)" }, { 704, "Tristeza (GS1)" }, { 709, "Prueba tu suerte (GS1)" },
	{ 708, "Coliseo (GS1)" }, { 707, "Carrera de Colosso (GS1)" }, { 720, "Sanctasanctorum (GS1)" }, { 721, "Bosque (GS1)" },
	{ 724, "Cueva (GS1)" }, { 723, "Mazmorra (GS1)" }, { 725, "Desierto (GS1)" }, { 728, "Faro de Babi (GS1)" }, { 729, "Laberinto (GS1)" },
	{ 730, "Tema de Babi (GS1)" }, { 727, "Faro de Mercurio (GS1)" }, { 743, "Faro de Venus (GS1)" }, { 722, "Estrellas elementales (GS1)" },
};
static const struct GsBgmSong gsBgmBattle1[] = {
	{ 0, "la del juego" }, { 50, "Isaac / Hans" }, { 51, "Saturos" }, { 52, "Jefe" }, { 53, "Saturos y Menardi" },
	{ 54, "Dragon Fusion" }, { 55, "Vs. (cable)" }, { 76, "Colosso" },
};
static const struct GsBgmSong gsBgmMap1[] = {
	{ 0, "la del juego" }, { 42, "Mapa" }, { 41, "Mar de Karagol" },
	{ 0 | GS_BGM_ZERO, "Aldea" }, { 1, "Pueblo" }, { 2, "Pueblo inquieto" }, { 26, "Aldea remota" }, { 6, "Puerto" }, { 10, "Tolbi" },
	{ 3, "Palacio" }, { 5, "Templo" }, { 4, "Tristeza" }, { 9, "Prueba tu suerte" }, { 8, "Coliseo" }, { 7, "Carrera de Colosso" },
	{ 20, "Sanctasanctorum" }, { 21, "Bosque" }, { 24, "Cueva" }, { 23, "Mazmorra" }, { 25, "Desierto" }, { 28, "Faro de Babi" },
	{ 29, "Laberinto" }, { 30, "Tema de Babi" }, { 27, "Faro de Mercurio" }, { 43, "Faro de Venus" }, { 22, "Estrellas elementales" },
};
// The Lost Age's battle and map, then Golden Sun's.
static const struct {
	const struct GsBgmSong* songs;
	int count;
	int y; // its label's touch area, 26 high
} gsBgmLists[4] = {
	{ gsBgmBattle, sizeof(gsBgmBattle) / sizeof(*gsBgmBattle), 54 },
	{ gsBgmMap, sizeof(gsBgmMap) / sizeof(*gsBgmMap), 2 },
	{ gsBgmBattle1, sizeof(gsBgmBattle1) / sizeof(*gsBgmBattle1), 54 },
	{ gsBgmMap1, sizeof(gsBgmMap1) / sizeof(*gsBgmMap1), 2 },
};
#define GS_BGM_X 100
static int gsBgmChoice[4] = { 0 };
static int gsBgmShown = -1; // the list on screen

static uint32_t _gsBgmHeader(const struct GBA* gba, int song) {
	const uint8_t* rom = (const uint8_t*) gba->memory.rom;
	uint32_t at = gsBgmTable + (song & ~GS_BGM_ZERO) * 8, header, player;
	if (at + 8 > gba->memory.romSize) {
		return 0;
	}
	memcpy(&header, rom + at, 4);
	memcpy(&player, rom + at + 4, 4);
	uint32_t off = header - GBA_BASE_ROM0;
	if ((player & 0xFFFF) != 1 || off + 8 + 10 * 4 > gba->memory.romSize || !rom[off] || rom[off] > 10) {
		return 0;
	}
	return header;
}

static bool _gsBgmStart(struct GBA* gba, uint32_t header) {
	uint8_t* ew = (uint8_t*) gba->memory.wram;
	uint8_t* info = ew + gsBgmPlayer;
	const uint8_t* song = (const uint8_t*) gba->memory.rom + (header - GBA_BASE_ROM0);
	uint32_t ident, tracks, tone;
	memcpy(&ident, info + 0x34, 4);
	memcpy(&tracks, info + 0x2C, 4);
	memcpy(&tone, song + 4, 4);
	if (ident != 0x68736D53 || (tracks >> 24) != 2 || info[8] > 10 || (tracks & 0x3FFFF) + info[8] * 0x50 > GBA_SIZE_EWRAM) {
		return false;
	}
	static const uint16_t d = 150, u = 256;
	memset(info + 4, 0, 4);
	memcpy(info, &header, 4);
	memcpy(info + 0x30, &tone, 4);
	info[9] = song[2];
	memset(info + 0x0C, 0, 4);
	memcpy(info + 0x1C, &d, 2);
	memcpy(info + 0x20, &d, 2);
	memcpy(info + 0x1E, &u, 2);
	memset(info + 0x22, 0, 4);
	int i;
	for (i = 0; i < info[8]; ++i) {
		uint8_t* track = ew + (tracks & 0x3FFFF) + i * 0x50;
		// Its notes off: each channel's status and its link to the track.
		uint32_t chan;
		memcpy(&chan, track + 0x20, 4);
		int guard;
		for (guard = 0; chan && guard < 16; ++guard) {
			uint8_t* c = (chan >> 24) == 2 ? ew + (chan & 0x3FFFF) : (chan >> 24) == 3 ? (uint8_t*) gba->memory.iwram + (chan & 0x7FFF) : NULL;
			if (!c || (chan & 0x3FFFF) > 0x3FF00) {
				break;
			}
			int psg = c[1] & 7;
			if (c[0] && psg) { // the driver's CgbOscOff
				static const uint16_t off[5][2] = { { 0, 0 }, { 0x62, 0x64 }, { 0x68, 0x6C }, { 0x70, 0 }, { 0x78, 0x7C } };
				if (psg <= 4) {
					GBAIOWrite(gba, off[psg][0], psg == 3 ? 0 : 0x0800);
					if (off[psg][1]) {
						GBAIOWrite(gba, off[psg][1], 0x8000);
					}
				}
			}
			c[0] = 0;
			memset(c + 0x2C, 0, 4);
			memcpy(&chan, c + 0x34, 4);
		}
		memset(track + 0x20, 0, 4);
		track[0] = 0;
		if (i < song[0]) {
			track[0] = 0xC0;
			memcpy(track + 0x40, song + 8 + i * 4, 4);
		}
	}
	return true;
}

// The touch the three lists below share: a tap, repeated while held.
static bool gsPickFire = false;
static bool gsPickFirst = false; // not a repeat
static int gsPickX = 0, gsPickY = 0;
static void _gsPickUpdate(void) {
	static int held = 0;
	gsPickFire = gsPickFirst = false;
	if (!(hidKeysHeld() & KEY_TOUCH)) {
		held = 0;
		return;
	}
	touchPosition touch;
	hidTouchRead(&touch);
	gsPickX = touch.px;
	gsPickY = touch.py;
	++held;
	gsPickFirst = held == 1;
	gsPickFire = held == 1 || (held > 30 && held % 6 == 0);
}

// The backdrop of the battles, changed while they go on: its
// picture (an asset of the ROM: 128 colours, then 256x120 pixels as steps
// between neighbours) goes to BG1's tiles and to the palette, in VRAM and in
// the battle's own copy, and its number where the battle keeps it, for when an
// animation brings it back. Only while the screen is as the battle left it.
// Golden Sun's backdrops are among The Lost Age's, under other numbers.
#define GS_BD_TILES 0x8000
#define GS_BD_COLOUR 96
// Which lists the game on screen takes: 0 Golden Sun's, 1 The Lost Age's
// (Spanish and English), -1 none.
static int _gsListsOf(const struct GBA* gba) {
	if (!gba->memory.rom) {
		return -1;
	}
	const char* code = (const char*) gba->memory.rom + 0xAC;
	if (gba->memory.romSize == 0x1000000 && (!memcmp(code, "AGFE", 4) || !memcmp(code, "AGFS", 4))) {
		return 1;
	}
	return gsRomGame != GS_GAME_OTHER && !gsRomIsGs2(code, gba->memory.romSize) ? 0 : -1;
}

struct GsBackdrop {
	uint8_t id;
	const char* name;
};
struct GsBackdropGame {
	uint32_t assets; // the table of pointers, in the ROM
	uint16_t context; // the pointer to the battle's context, in IWRAM
	uint16_t id; // in that context
	uint16_t palette;
};
static const struct GsBackdrop gsBackdrops2[] = {
	{ 0, "el del juego" }, { 70, "Campo" }, { 66, "Arboleda" }, { 74, "Rocas" }, { 72, "Bosque" }, { 80, "Palmeras" }, { 76, "Canon" },
	{ 77, "Tierra rosada" }, { 78, "Tierra rosada 2" }, { 84, "Montana" }, { 87, "Desfiladero" }, { 93, "Rocas rojas" }, { 107, "Laguna" },
	{ 89, "Cascadas" }, { 71, "Playa" }, { 109, "Nieve" }, { 110, "Ventisca" }, { 111, "Nieve descartada" }, { 73, "Cueva con agua" },
	{ 75, "Cueva azul" }, { 88, "Cueva de lava" }, { 90, "Cueva verde" }, { 103, "Cueva morada" }, { 82, "Bodega" }, { 83, "Cubierta" },
	{ 79, "Templo" }, { 81, "Engranajes" }, { 85, "Ruinas" }, { 86, "Templo dorado" }, { 91, "Ruinas con agua" }, { 92, "Ruinas verdes" },
	{ 94, "Templo de lava" }, { 108, "Piramides" }, { 97, "Faro morado" }, { 98, "Torre morada" }, { 99, "Torre naranja" },
	{ 100, "Cima de dragones" }, { 112, "Cima de dragones 2" }, { 101, "Faro helado" }, { 102, "Orbe morado" }, { 104, "Boca de dragon" },
	{ 105, "Dragon rojo" }, { 106, "Dragon helado" }, { 96, "Mar morado" }, { 95, "Arena" }, { 43, "Colosso" },
	{ 40, "GS1: Rocas" }, { 63, "GS1: Selva" }, { 52, "GS1: Bosque" }, { 56, "GS1: Claro" }, { 68, "GS1: Bosque viejo" }, { 59, "GS1: Bosque maldito" },
	{ 64, "GS1: Playa" }, { 65, "GS1: Nieve" }, { 47, "GS1: Desierto" }, { 51, "GS1: Desierto 2" }, { 48, "GS1: Cueva" }, { 55, "GS1: Cueva con agua" },
	{ 57, "GS1: Cueva de aranas" }, { 42, "GS1: Cueva 2" }, { 67, "GS1: Mina" }, { 50, "GS1: Ruinas" }, { 49, "GS1: Ruinas verdes" },
	{ 46, "GS1: Faro de Venus" }, { 61, "GS1: Faro de Mercurio" }, { 53, "GS1: Orbe azul" }, { 44, "GS1: Cima (fuego)" }, { 45, "GS1: Cima" },
	{ 58, "GS1: Almacen" }, { 60, "GS1: Barco" }, { 54, "GS1: Barco 2" }, { 41, "GS1: Bodega" },
	{ 69, "Cielo morado" }, { 113, "Atardecer" }, { 118, "Sol" }, { 115, "Dunas" }, { 116, "Tormenta" }, { 117, "Mundo" }, { 119, "Espacio" },
	{ 120, "Atmosfera" }, { 39, "Luna" },
};
static const struct GsBackdrop gsBackdrops1[] = {
	{ 0, "el del juego" }, { 56, "Pradera" }, { 29, "Rocas" }, { 53, "Selva" }, { 41, "Bosque" }, { 45, "Claro" }, { 58, "Bosque viejo" },
	{ 49, "Bosque maldito" }, { 52, "Aldea con lluvia" }, { 54, "Playa" }, { 55, "Nieve" }, { 36, "Desierto" }, { 40, "Desierto 2" },
	{ 37, "Cueva" }, { 44, "Cueva con agua" }, { 47, "Cueva con lago" }, { 46, "Cueva de aranas" }, { 31, "Cueva 2" }, { 57, "Mina" },
	{ 39, "Ruinas" }, { 38, "Ruinas verdes" }, { 35, "Faro de Venus" }, { 51, "Faro de Mercurio" }, { 42, "Orbe azul" }, { 34, "Cima" },
	{ 33, "Cima (fuego)" }, { 32, "Colosso" }, { 48, "Almacen" }, { 50, "Barco" }, { 43, "Barco 2" }, { 30, "Bodega" }, { 59, "Cielo morado" },
	{ 60, "Dunas" }, { 61, "Tormenta" },
};
// Golden Sun's, then The Lost Age's.
static const struct {
	const struct GsBackdrop* list;
	int count;
} gsBackdrops[2] = {
	{ gsBackdrops1, sizeof(gsBackdrops1) / sizeof(*gsBackdrops1) },
	{ gsBackdrops2, sizeof(gsBackdrops2) / sizeof(*gsBackdrops2) },
};
static int gsBdChoice[2] = { 0 };
static int gsBdGame = 0; // the game on screen
static bool gsBdShown = false;
static int gsBdY = 54;

static bool _gsBackdropLoad(struct GBA* gba, const struct GsBackdropGame* game, unsigned id, uint32_t context) {
	const uint8_t* rom = (const uint8_t*) gba->memory.rom;
	uint32_t at;
	memcpy(&at, rom + game->assets + id * 4, 4);
	at -= GBA_BASE_ROM0;
	if (at > gba->memory.romSize - 0x10000) {
		return false;
	}
	const uint8_t* from = rom + at + 256;
	uint8_t* vram = (uint8_t*) gba->video.vram + GS_BD_TILES;
	uint32_t bits = 0;
	int have = 0, colour = 0, x, y;
	for (y = 0; y < 120; ++y) {
		for (x = 0; x < 256; ++x) {
			while (have <= 24) {
				bits |= (uint32_t) *from++ << have;
				have += 8;
			}
			// Low bits first: the same colour, a small, a middling or a large
			// step either way, or a colour by itself.
			int used;
			if (!(bits & 3)) {
				used = 2;
			} else if (bits & 1) {
				bool far = bits & 2;
				int step = far ? 3 + ((bits >> 3) & 7) : 1 + ((bits >> 3) & 1);
				colour += bits & 4 ? -step : step;
				used = far ? 6 : 4;
			} else if (bits & 4) {
				colour = bits >> 3;
				used = 10;
			} else {
				int step = 11 + ((bits >> 4) & 15);
				colour += bits & 8 ? -step : step;
				used = 8;
			}
			colour &= 127;
			bits >>= used;
			have -= used;
			vram[(y >> 3) * 2048 + (x >> 3) * 64 + (y & 7) * 8 + (x & 7)] = GS_BD_COLOUR + colour;
		}
	}
	for (x = 0; x < 256 * 120; x += 2) {
		gba->video.renderer->writeVRAM(gba->video.renderer, GS_BD_TILES + x);
	}
	uint8_t* ew = (uint8_t*) gba->memory.wram;
	memcpy(ew + context + game->palette, rom + at, 256);
	for (x = 0; x < 128; ++x) {
		uint16_t c;
		memcpy(&c, rom + at + x * 2, 2);
		gba->video.palette[GS_BD_COLOUR + x] = c;
		gba->video.renderer->writePalette(gba->video.renderer, (GS_BD_COLOUR + x) * 2, c);
	}
	uint16_t number = id;
	memcpy(ew + context + game->id, &number, 2);
	return true;
}

static bool gsBdContains(int x, int y) {
	return gsBdShown && x >= 100 && y >= gsBdY && y < gsBdY + 26;
}

static void _gsBackdropUpdate(struct mGUIRunner* runner) {
	gsBdShown = false;
	if (runner->core->platform(runner->core) != mPLATFORM_GBA || !gsUiGame.on || !gsEncCounter || !gsExtrasOn) {
		return;
	}
	struct GBA* gba = runner->core->board;
	static const struct GsBackdropGame games[3] = {
		{ 0x680000, 0x24, 0x670, 0x56C }, // The Lost Age
		{ 0x321800, 0x1E74, 0x648, 0x544 }, // Golden Sun in Spanish
		{ 0x320000, 0x1E74, 0x648, 0x544 }, // in English, and Reloaded
	};
	const int lists = _gsListsOf(gba);
	if (lists < 0) {
		return;
	}
	const struct GsBackdropGame* game = &games[lists ? 0 : gsRomGame == GS_GAME_SPAIN ? 1 : 2];
	gsBdGame = lists;
	const int count = gsBackdrops[gsBdGame].count;
	int* choice = &gsBdChoice[gsBdGame];
	static int own = -1; // the battle's, while another one is up
	const uint16_t* io = gba->memory.io;
	const bool battle = (io[0] & 7) == 1;
	gsBdY = battle ? 166 : 54;
	gsBdShown = gsEncButton || (battle && gsFrameReq.layout != 3);
	if (gsPickFire && gsBdContains(gsPickX, gsPickY)) {
		*choice = (*choice + (gsPickX < 210 ? count - 1 : 1)) % count;
	}
	if (!battle) {
		own = -1;
		return;
	}
	uint32_t context;
	memcpy(&context, (const uint8_t*) gba->memory.iwram + game->context, 4);
	if ((context >> 24) != 2 || (context & 3) || (context &= 0x3FFFF) > GBA_SIZE_EWRAM - 0x800 || (io[0x0A >> 1] & ~3) != 0x1F80 ||
	    memcmp(&gba->video.palette[GS_BD_COLOUR], (const uint8_t*) gba->memory.wram + context + game->palette, 256)) {
		return;
	}
	uint16_t now;
	memcpy(&now, (const uint8_t*) gba->memory.wram + context + game->id, 2);
	int want = *choice ? gsBackdrops[gsBdGame].list[*choice].id : own;
	if (want >= 0 && want != now) {
		if (own < 0) {
			own = now;
		}
		_gsBackdropLoad(gba, game, want, context);
	}
}

// The enemies of the next battles chosen by touch in the field, to see the
// bosses. Every formation of the ROM's copy in memory becomes the boss's; "los del juego" puts the table
// back. In measurement builds the boss's HP goes up to outlast any number of
// summons. The Lost Age's formations (24 bytes: five IDs less 8 as halfwords,
// then least and most of each at +10 and +15) and enemy data (76 bytes, HP at
// +16) are where GSRecomp's notes give them. Golden Sun's: 16 bytes (a flag,
// five IDs less 8 as bytes, least and most at +6 and +11) and 84.
#define GS_FOE_HP 30000
struct GsFoe {
	uint16_t row;
	const char* name;
};
static const struct GsFoe gsFoes2[] = {
	{ 0, "los del juego" }, { 53, "Chestbeaters" }, { 55, "Rey Escorpion" }, { 56, "Briggs" }, { 59, "Aqua Hydra" }, { 61, "Serpiente" },
	{ 66, "Avimander" }, { 67, "Poseidon" }, { 69, "Moapa y caballeros" }, { 74, "Karst y Agatio" }, { 77, "Dragones de fuego" },
	{ 78, "Doom Dragon" }, { 233, "Sentinel" }, { 221, "Valukar" }, { 176, "Star Magician" }, { 230, "Dullahan" },
};
static const struct GsFoe gsFoes1[] = {
	{ 0, "los del juego" }, { 106, "Tret" }, { 108, "Saturos" }, { 139, "Simio asesino" }, { 158, "Estatua de Hydros" }, { 170, "Manticora" },
	{ 213, "Kraken" }, { 242, "Navampa" }, { 266, "Toadonpa" }, { 288, "Lagarto de tormenta" }, { 289, "Lagarto de tempestad" },
	{ 346, "Saturos y Menardi" }, { 347, "Dragon Fusion" }, { 294, "Grifos" }, { 296, "Rey lagarto" }, { 297, "Quimeras" },
	{ 301, "Cerberos" }, { 302, "Deadbeard" },
};
static const struct GsFoeList {
	const struct GsFoe* foes;
	int count;
	int rows, row; // the table's rows and their size
	int most; // where in a row the most of each is
	int data; // an enemy's size
} gsFoeLists[2] = {
	{ gsFoes1, sizeof(gsFoes1) / sizeof(*gsFoes1), 380, 16, 11, 0x54 },
	{ gsFoes2, sizeof(gsFoes2) / sizeof(*gsFoes2), 0x294, 24, 15, 0x4C },
};
static int gsFoeGame = 0; // the game on screen: its list
#define GS_FOES (gsFoeLists[gsFoeGame].count)
static int gsFoeChoice = 0;
// Chosen in a battle: a moment after the last touch, back to a state one step
// before one (arena_en.ss / arena_es.ss / arena_gs1.ss next to the logs) and walked into it.
// Where the game was is kept first (before_arena.ss): "los del juego", chosen in
// a battle, goes back there.
#define GS_FOE_BACK "/3ds/mgba/before_arena.ss"
static bool gsFoeAway = false;
static int gsFoeWait = 0;
#ifdef GS_PERF_LOG
static int gsFoeLater = 0;
static int gsFoeFrames = 0;
#endif
static int gsFoeWalk = 0;
static bool gsFoeShown = false;
static int gsFoeY = 28; // its label's: under the music's

static unsigned _gsFoeId(const uint8_t* row, int i) {
	return gsFoeGame ? row[i * 2] | (row[i * 2 + 1] << 8) : row[1 + i];
}

static void _gsFoeApply(struct GBA* gba, int choice) {
	static uint8_t table[0x294 * 24];
	static uint16_t hp[5];
	static uint32_t hpAt[5];
	static const void* savedRom = NULL;
	static uint32_t savedId = 0;
	static int applied = 0;
	const struct GsFoeList* list = &gsFoeLists[gsFoeGame];
	const size_t size = list->rows * list->row;
	uint8_t* rom = (uint8_t*) gba->memory.rom;
	uint32_t id;
	memcpy(&id, rom + 0xAC, 4);
	uint32_t rows, data;
	if (gsFoeGame) {
		const bool english = rom[0xAF] == 'E';
		rows = english ? 0x12CE7C : 0x12CE94;
		data = english ? 0xB9E7C : 0xC2E88;
	} else {
		rows = gsRomGame == GS_GAME_SPAIN ? 0xC9C50 : gsRomGame == GS_GAME_ENGLISH ? 0xC5C38 : 0xC5C50;
		data = gsRomGame == GS_GAME_SPAIN ? 0x85EC8 : 0x80EC8;
	}
	if (savedRom != rom || savedId != id) {
		memcpy(table, rom + rows, size);
		savedRom = rom;
		savedId = id;
		applied = 0;
	}
	if (applied == choice) {
		return;
	}
	int i;
	if (applied) {
		memcpy(rom + rows, table, size);
		for (i = 0; i < 5; ++i) {
			if (hpAt[i]) {
				memcpy(rom + hpAt[i], &hp[i], 2);
			}
		}
	}
	memset(hpAt, 0, sizeof(hpAt));
	applied = choice;
	if (!choice) {
		return;
	}
	const uint8_t* boss = &table[list->foes[choice].row * list->row];
	for (i = 1; i < list->rows; ++i) {
		const uint8_t* most = &table[i * list->row + list->most];
		if (most[0] | most[1] | most[2] | most[3] | most[4]) {
			memcpy(rom + rows + i * list->row, boss, list->row);
		}
	}
#ifdef GS_PERF_LOG
	for (i = 0; i < 5; ++i) {
		unsigned foe = _gsFoeId(boss, i);
		uint16_t much = GS_FOE_HP;
		int k;
		for (k = 0; k < i; ++k) { // (a pair of the same: once)
			if (hpAt[k] == data + foe * list->data + 0x10) {
				foe = 0;
			}
		}
		if (foe) {
			hpAt[i] = data + foe * list->data + 0x10;
			memcpy(&hp[i], rom + hpAt[i], 2);
			memcpy(rom + hpAt[i], &much, 2);
		}
	}
#else
	UNUSED(data);
#endif
}

static bool gsFoeContains(int x, int y) {
	return gsFoeShown && x >= GS_BGM_X && y >= gsFoeY && y < gsFoeY + 26;
}

static void _gsFoeUpdate(struct mGUIRunner* runner) {
	gsFoeShown = false;
	if (runner->core->platform(runner->core) != mPLATFORM_GBA || !gsUiGame.on || !gsEncCounter) {
		return;
	}
	struct GBA* gba = runner->core->board;
	const char* code = (const char*) gba->memory.rom + 0xAC;
	const int game = _gsListsOf(gba);
	if (game < 0) {
		return;
	}
	if (game != gsFoeGame) { // the other game's choice means nothing here
		gsFoeGame = game;
		gsFoeChoice = 0;
	}
	if (!gsExtrasOn) {
		gsFoeWait = gsFoeWalk = 0;
		_gsFoeApply(gba, 0);
		return;
	}
	// Another state loaded, or the game reset: what was kept isn't this game's.
	static int lastFrame = 0;
	if ((unsigned) (gba->video.frameCounter - lastFrame) > 8) {
		gsFoeAway = false;
	}
	lastFrame = gba->video.frameCounter;
	const bool battle = (gba->memory.io[0] & 7) == 1;
	const char* arena = code[3] == 'E' ? "/3ds/mgba/arena_en.ss" : "/3ds/mgba/arena_es.ss";
	if (!game) {
		arena = gsRomGame == GS_GAME_SPAIN ? "/3ds/mgba/arena_gs1.ss" : NULL;
	}
	static int hasArena = -1, arenaOf = -1;
	if (!arena) {
		hasArena = 0;
	} else if (hasArena < 0 || arenaOf != code[3] + game) {
		arenaOf = code[3] + game;
		struct VFile* vf = VFileOpen(arena, O_RDONLY);
		hasArena = vf != NULL;
		if (vf) {
			vf->close(vf);
		}
	}
	if (gsFoeWalk && (battle || !--gsFoeWalk)) {
		gsFoeWalk = 0;
	}
	gsFoeY = battle ? 80 : 28;
	gsFoeShown = !gsFoeWalk && (gsEncButton || (battle && hasArena && gsFrameReq.layout != 3));
	if (gsPickFire && gsFoeContains(gsPickX, gsPickY)) {
		gsFoeChoice = (gsFoeChoice + (gsPickX < (GS_BGM_X + 320) / 2 ? GS_FOES - 1 : 1)) % GS_FOES;
		gsFoeWait = battle || (gsFoeAway && !gsFoeChoice) ? 75 : 0;
	}
#ifdef GS_PERF_LOG
	// Scripted: a boss at frame 300 and back at 1100.
	if (gsFoeLater > 0 && gsFoeLater < GS_FOES && (++gsFoeFrames == 300 || gsFoeFrames == 1100)) {
		gsFoeChoice = gsFoeFrames == 300 ? gsFoeLater : 0;
		gsFoeWait = 75;
	}
#endif
	_gsFoeApply(gba, gsFoeChoice);
	if (gsFoeWait && !--gsFoeWait) {
		struct VFile* vf;
		bool kept = gsFoeAway;
		if (gsFoeChoice && !kept && (vf = VFileOpen(GS_FOE_BACK, O_CREAT | O_TRUNC | O_RDWR))) {
			kept = mCoreSaveStateNamed(runner->core, vf, SAVESTATE_RTC | SAVESTATE_METADATA);
			vf->close(vf);
		}
		// (Not kept: no leaving either.)
		vf = kept ? VFileOpen(gsFoeChoice ? arena : GS_FOE_BACK, O_RDONLY) : NULL;
		if (vf) {
			if (mCoreLoadStateNamed(runner->core, vf, SAVESTATE_RTC)) {
				gsFoeWalk = gsFoeChoice ? 600 : 0;
				gsFoeAway = gsFoeChoice;
				lastFrame = gba->video.frameCounter;
			}
			vf->close(vf);
		}
	}
}

static bool gsTeamContains(int x, int y);
static bool gsBgmContains(int x, int y) {
	return gsTeamContains(x, y) || gsFoeContains(x, y) || gsBdContains(x, y) ||
	    (gsBgmShown >= 0 && x >= GS_BGM_X && y >= gsBgmLists[gsBgmShown].y && y < gsBgmLists[gsBgmShown].y + 26);
}

static void _gsBgmUpdate(struct mGUIRunner* runner) {
	gsBgmShown = -1;
	if (runner->core->platform(runner->core) != mPLATFORM_GBA || !gsUiGame.on || !gsEncCounter || !gsExtrasOn || gsTeamOpen || gsWindowUp) {
		return;
	}
	struct GBA* gba = runner->core->board;
	const struct GBACartridge* cart = (const struct GBACartridge*) gba->memory.rom;
	int first = 0;
	if (!cart) {
		return;
	} else if (gsRomIsGs2((const char*) &cart->id, gba->memory.romSize)) {
		gsBgmTable = 0x1C4530;
		gsBgmPlayer = 0x6A90;
	} else if (gsRomGame != GS_GAME_OTHER) {
		first = 2;
		gsBgmTable = gsRomGame == GS_GAME_SPAIN ? 0xFEE84 : 0xFC684;
		gsBgmPlayer = 0x4290;
	} else {
		return;
	}
	// The list of what plays now (neither: the victory, a town, a silence).
	uint32_t now;
	memcpy(&now, (const uint8_t*) gba->memory.wram + gsBgmPlayer, 4);
	int l, i;
	for (l = first; l < first + 2 && gsBgmShown < 0; ++l) {
		for (i = 1; i < gsBgmLists[l].count; ++i) {
			if (now && now == _gsBgmHeader(gba, gsBgmLists[l].songs[i].song)) {
				gsBgmShown = l;
				break;
			}
		}
	}
	if (gsBgmShown < 0) {
		return;
	}
	l = gsBgmShown;
	// What the game itself last started, to give it back.
	static uint32_t own = 0, started = 0, table = 0;
	if (now != started || table != gsBgmTable) {
		own = now;
		started = 0;
		table = gsBgmTable;
	}
	if (gsPickFire && gsPickX >= GS_BGM_X && gsPickY >= gsBgmLists[l].y && gsPickY < gsBgmLists[l].y + 26) {
		// The left half goes back, the right one on.
		gsBgmChoice[l] = (gsBgmChoice[l] + (gsPickX < (GS_BGM_X + 320) / 2 ? gsBgmLists[l].count - 1 : 1)) % gsBgmLists[l].count;
	}
	if (gsBgmChoice[l]) {
		uint32_t want = _gsBgmHeader(gba, gsBgmLists[l].songs[gsBgmChoice[l]].song);
		if (want && now != want && _gsBgmStart(gba, want)) {
			started = want;
		}
	} else if (started && now != own && _gsBgmStart(gba, own)) {
		started = 0;
	}
	// Not over a menu or a text of the field.
	if ((l & 1) && !gsEncButton) {
		gsBgmShown = -1;
	}
}

// Every frame: the random battles label (shown in the field and on the world
// map: past the start menu, map 1, and not in battle, mode 1), its touch,
// and with battles off the counter kept at 0.
static int gsFoeWalk;
static void _gsEncUpdate(struct mGUIRunner* runner) {
	gsEncButton = false;
	gsRewShown = false;
	if (gsFoeWalk) {
		return;
	}
	if (!gsEncCounter || !gsUiGame.on) {
		return;
	}
	struct GBA* gba = runner->core->board;
	uint8_t* ew = (uint8_t*) gba->memory.wram;
	uint16_t mapId = ew[gsUiGame.mapId] | (ew[gsUiGame.mapId + 1] << 8);
	const bool battle = (gba->memory.io[0] & 7) == 1;
	// Not over the field's windows (menus, texts) when those go to the bottom
	// screen: BG0 has nothing but them there.
	const uint16_t dispcnt = gba->memory.io[0];
	gsWindowUp = !battle && gsUiFieldStyle &&
	    ((ew[gsUiGame.menu] && gsUiFieldStyle >= 2) || ((dispcnt & 0x107) == 0x100 && _bg0Covered(gba, 0, 20, 20) > 20));
	const bool labels = screenMode >= SM_PA_TOP && gsEncLabelsShown && !gsTeamOpen && !gsWindowUp;
	gsEncButton = labels && !battle && mapId >= 2;
	gsRewShown = gsEncButton || (labels && battle && gsFrameReq.layout != 3);
	gsRewY = battle ? GS_REW_BATTLE_Y : GS_REW_BTN_Y;
	// The touch's start (input is scanned more than once a frame).
	static bool touching = false;
	bool touched = (hidKeysHeld() & KEY_TOUCH) && !touching;
	touching = hidKeysHeld() & KEY_TOUCH;
	if (touched) {
		touchPosition touch;
		hidTouchRead(&touch);
		if (_gsEncOnlyContains(touch.px, touch.py)) {
			static const int next[4] = { 2, 0, 3, 1 }; // on > 50% > 25% > off > on
			gsEncMode = next[gsEncMode & 3];
			mCoreConfigSetIntValue(&runner->config, "gsEncounters", gsEncMode);
			mCoreConfigSave(&runner->config);
		} else if (_gsRewButtonContains(touch.px, touch.py)) {
			gsRewardMode = (gsRewardMode + 1) % 5;
			_gsRewardApply();
			mCoreConfigSetIntValue(&runner->config, "gsRewards", gsRewardMode);
			mCoreConfigSave(&runner->config);
		}
	}
	if (battle || mapId < 2) {
		gsEncTracking = false;
		return;
	}
	uint32_t counter;
	memcpy(&counter, ew + gsEncCounter, 4);
	if (gsEncMode == 1) {
		counter = 0;
	} else if (gsEncMode >= 2 && gsEncTracking && counter > gsEncLast) {
		// Only half / a quarter of this frame's rise stays.
		counter = gsEncLast + (counter - gsEncLast) / (gsEncMode == 2 ? 2 : 4);
	}
	memcpy(ew + gsEncCounter, &counter, 4);
	gsEncLast = counter;
	gsEncTracking = true;
}

// The team: who fights, picked in a panel on the bottom screen by touching the
// characters in the order wanted (La Edad Perdida's first four fight, the
// rest wait as its later chapters have it; Golden Sun takes four). The game
// keeps a bit per character that joined (EWRAM 0x02000040, the first of its
// event flags) and their order (gsL.party); the characters' records (0x14C
// bytes: name, level at +F, max HP at +34) are there from the start, before
// the story brings them in. What the story had goes to a file, so it can be
// put back: whoever joined or left meanwhile stays joined or gone.
#define GS_TEAM_FLAGS 0x40
#define GS_TEAM_RECORD 0x14C
#define GS_TEAM_X 210
#define GS_TEAM_Y (gsTeamBattle ? 108 : 80)
static bool gsTeamShown = false;
static uint8_t gsTeamPick[GS_LEADER_CHARS];
static int gsTeamCount = 0;
static bool gsTeamBattle = false; // opened in a battle: only skins
static int gsTeamMode = 1;
static uint8_t gsTeamSkin[GS_LEADER_CHARS]; // the panel's, until Done
static uint8_t gsTeamValid = 0;
static bool gsTeamChanged = false; // the file is there
static uint8_t gsTeamWas[1 + GS_LEADER_CHARS], gsTeamSet; // before (flags, order); the flags put

static uint8_t* _gsTeamRecord(struct GBA* gba, int c) {
	return (uint8_t*) gba->memory.wram + (gsL.gs2 ? 0x520 : 0x500) + c * GS_TEAM_RECORD;
}

// What a skin brings besides the drawing, only while a battle lasts: the
// enemy's name and attacks (mode 1), its level and stats too (mode 2). The
// characters' records hold it from the first enemy alive until the last one
// falls (or the field is back), so that the experience, the levels and what
// they teach, and every save, are the character's own. The record as it was
// goes in the save states made meanwhile. Seen in the game: a new class
// builds the Psynergy list again; the stats come from the base ones, by the
// class's tenths, and at most 1999 HP; +14 is the HP left, in 1/0x4000.
#define GS_FORM_MOVES 8
struct GSFormHero {
	uint8_t on, skin, mode, moves;
	uint16_t move[GS_FORM_MOVES];
	uint16_t hp, pp, maxHp, maxPp; // as put
	uint8_t was[0x58]; // the record up to the Psynergy list
	uint32_t list[32];
};
static struct GSForms {
	char tag[4];
	struct GSFormHero hero[GS_LEADER_CHARS];
} gsForms;
static uint32_t gsFormFoes, gsFormAbilities, gsFormClasses; // ROM offsets; 0: no forms in this game

static void _gsFormSetup(struct GBA* gba) {
	static const uint32_t at[2][3] = { { 0xB9E7C, 0xB7C14, 0xC15F4 }, { 0xC2E88, 0xC0C20, 0xCA600 } };
	const uint8_t* rom = (const uint8_t*) gba->memory.rom;
	int i;
	gsFormFoes = 0;
	for (i = 0; i < 2 && gsSkinOk; ++i) {
		// Saturos's 3000 HP and first attack, Attack's row and the first
		// class's tenths tell them.
		const uint8_t* foe = rom + at[i][0] + 0x4C * (0x162 - 8);
		static const uint8_t attack[4] = { 1, 0x83, 4, 0 }, squire[6] = { 11, 8, 11, 10, 11, 10 };
		if (_gsFormIn16(foe + 0x10) == 3000 && _gsFormIn16(foe + 0x2E) == 0x200 && !memcmp(rom + at[i][1] + 12, attack, 4) &&
		    !memcmp(rom + at[i][2] + 84 + 8, squire, 6)) {
			gsFormFoes = at[i][0];
			gsFormAbilities = at[i][1];
			gsFormClasses = at[i][2];
			break;
		}
	}
}

// The attacks a character can use: not Attack and Defend, which have their
// own commands, nor what only makes sense on the enemies' side.
static int _gsFormMoves(struct GBA* gba, int skin, uint16_t* move) {
	static const uint16_t water[GS_FORM_MOVES] = { 0x1D, 0x19, 0x20, 0x22, 0x26, 0x29, 0x5E, 0x60 }; // Alex
	static const uint16_t never[] = { 0x1F2, 0x2D5, 0x2D6, 0x2D8, 0x2D9, 0x2DA };
	int i, j, n = 0;
	for (i = 0; i < GS_FORM_MOVES; ++i) {
		unsigned id = gsSkins[skin].foe == 1 ? water[i] :
		    _gsFormIn16((const uint8_t*) gba->memory.rom + gsFormFoes + 0x4C * (gsSkins[skin].foe - 8) + 0x2E + i * 2);
		bool ok = id > 2 && id <= 0x2DE;
		for (j = 0; j < n; ++j) {
			ok = ok && move[j] != id;
		}
		for (j = 0; j < (int) (sizeof(never) / sizeof(*never)); ++j) {
			ok = ok && never[j] != id;
		}
		if (ok) {
			move[n++] = id;
		}
	}
	return n;
}

static void _gsFormList(uint8_t* r, const struct GSFormHero* h) {
	uint32_t list[32] = { 0 };
	int i;
	for (i = 0; i < h->moves; ++i) {
		list[i] = 0x8000 | h->move[i];
	}
	memcpy(r + 0x58, list, sizeof(list));
}

#ifdef GS_PERF_LOG
static int gsPgoAt;
static void _gsFormLog(struct GBA* gba, int c, const char* what) {
	const uint8_t* r = _gsTeamRecord(gba, c);
	FILE* f = fopen("sdmc:/3ds/mgba/forms.log", "a");
	int i;
	if (!f) {
		return;
	}
	fprintf(f, "%d %-7s %-14.14s Lv%d base", c, what, r, r[0xF]);
	for (i = 0x10; i < 0x1E; i += 2) {
		fprintf(f, " %u", (unsigned) _gsFormIn16(r + i));
	}
	fprintf(f, " %u now", r[0x1E]);
	for (i = 0x34; i < 0x42; i += 2) {
		fprintf(f, " %u", (unsigned) _gsFormIn16(r + i));
	}
	fprintf(f, " %u class %u exp %u list", r[0x42], r[0x129], (unsigned) (_gsFormIn16(r + 0x124) | (_gsFormIn16(r + 0x126) << 16)));
	for (i = 0; i < 32; ++i) {
		if (_gsFormIn16(r + 0x58 + i * 4)) {
			fprintf(f, " %x", (unsigned) (_gsFormIn16(r + 0x58 + i * 4) & 0x3FFF));
		}
	}
	fputs("\n", f);
	fclose(f);
}
#else
#define _gsFormLog(gba, c, what)
#endif

static void _gsFormApply(struct GBA* gba, int c, int skin, int mode) {
	struct GSFormHero* h = &gsForms.hero[c];
	uint8_t* r = _gsTeamRecord(gba, c);
	const uint8_t* rom = (const uint8_t*) gba->memory.rom;
	int i;
	_gsFormLog(gba, c, "own");
	h->moves = _gsFormMoves(gba, skin, h->move);
	h->on = 1;
	h->skin = skin;
	h->mode = mode;
	memcpy(h->was, r, sizeof(h->was));
	memcpy(h->list, r + 0x58, sizeof(h->list));
	memset(r, 0, 15);
	strncpy((char*) r, gsSkins[skin].name, 14);
	if (h->moves) { // (some have only Attack: the character keeps his)
		_gsFormList(r, h);
	}
	if (mode == 2 && gsSkins[skin].foe > 1) {
		const uint8_t* foe = rom + gsFormFoes + 0x4C * (gsSkins[skin].foe - 8);
		const uint8_t* tenths = rom + gsFormClasses + 84 * r[0x129] + 8;
		r[0xF] = foe[0xF];
		uint32_t v[6]; // HP, PP, attack, defense, agility, luck
		for (i = 0; i < 6; ++i) {
			v[i] = i < 5 ? _gsFormIn16(foe + (i < 2 ? 0x10 + i * 2 : 0x10 + i * 2)) : foe[0x1A];
			if (i < 2 && v[i] > 1999) {
				v[i] = 1999;
			}
			if (i == 1 && v[i] < _gsFormIn16(r + 0x36)) {
				continue; // (some have none: the character's own then)
			}
			uint32_t base = tenths[i] ? (v[i] * 10 + tenths[i] - 1) / tenths[i] : v[i];
			if (i < 2) {
				_gsFormOut16(r + 0x10 + i * 2, base);
				uint32_t max = _gsFormIn16(r + 0x34 + i * 2), now = _gsFormIn16(r + 0x38 + i * 2);
				_gsFormOut16(r + 0x34 + i * 2, v[i]);
				uint32_t left = max ? (now * v[i] + max / 2) / max : 0;
				_gsFormOut16(r + 0x38 + i * 2, now && !left ? 1 : left);
				_gsFormOut16(r + 0x14 + i * 2, v[i] ? left * 0x4000 / v[i] : 0);
			} else if (i < 5) {
				_gsFormOut16(r + 0x18 + (i - 2) * 2, base);
				_gsFormOut16(r + 0x3C + (i - 2) * 2, v[i]);
			} else {
				r[0x1E] = base > 99 ? 99 : base;
				r[0x42] = v[i];
			}
		}
		// The elements' power and resistance, as the character of that level.
		for (i = 0; i < 8; ++i) {
			uint32_t power = 60 + foe[0xF] * 2;
			if (_gsFormIn16(r + 0x24 + i * 2) < power) {
				_gsFormOut16(r + 0x24 + i * 2, power);
			}
			if (_gsFormIn16(r + 0x48 + i * 2) < power) {
				_gsFormOut16(r + 0x48 + i * 2, power);
			}
		}
	}
	h->maxHp = _gsFormIn16(r + 0x34);
	h->maxPp = _gsFormIn16(r + 0x36);
	h->hp = _gsFormIn16(r + 0x38);
	h->pp = _gsFormIn16(r + 0x3A);
	_gsFormLog(gba, c, "put");
}

static void _gsFormUndo(struct GBA* gba, int c) {
	struct GSFormHero* h = &gsForms.hero[c];
	uint8_t* r = _gsTeamRecord(gba, c);
	int i;
	_gsFormLog(gba, c, "end");
	memcpy(r, h->was, 15);
	if (h->moves) {
		memcpy(r + 0x58, h->list, sizeof(h->list));
	}
	if (h->mode == 2 && gsSkins[h->skin].foe > 1) {
		uint32_t max[2] = { _gsFormIn16(r + 0x34), _gsFormIn16(r + 0x36) }, now[2] = { _gsFormIn16(r + 0x38), _gsFormIn16(r + 0x3A) };
		memcpy(r + 0xF, h->was + 0xF, 0x58 - 0xF);
		for (i = 0; i < 2; ++i) {
			uint32_t mine = _gsFormIn16(h->was + 0x34 + i * 2), left = _gsFormIn16(h->was + 0x38 + i * 2);
			// Untouched since then (the game may have put the maximum again): as it was.
			const uint32_t putMax = i ? h->maxPp : h->maxHp, put = i ? h->pp : h->hp;
			if (max[i] && now[i] * putMax != put * max[i] && !(now[i] == max[i] && put == putMax)) {
				left = (now[i] * mine + max[i] / 2) / max[i];
				left = now[i] && !left ? 1 : left > mine ? mine : left;
			}
			_gsFormOut16(r + 0x38 + i * 2, left);
			_gsFormOut16(r + 0x14 + i * 2, mine ? left * 0x4000 / mine : 0);
		}
	}
	h->on = 0;
	_gsFormLog(gba, c, "back");
}

// The game built his list again (another class): that is what he gets back,
// with what the class teaches at his own level; the attacks return.
static void _gsFormRebuilt(struct GBA* gba, int c) {
	struct GSFormHero* h = &gsForms.hero[c];
	uint8_t* r = _gsTeamRecord(gba, c);
	const uint8_t* teach = (const uint8_t*) gba->memory.rom + gsFormClasses + 84 * r[0x129] + 0x10;
	uint32_t list[32];
	int i, j, n = 0;
	memcpy(list, r + 0x58, sizeof(list));
	for (i = 0; i < 32 && i < h->moves && (list[i] & 0x3FFF) == h->move[i]; ++i) {
	}
	if (!h->moves || (i == h->moves && !list[i])) {
		return;
	}
	_gsFormLog(gba, c, "rebuilt");
	memset(h->list, 0, sizeof(h->list));
	// The class's, in its order, by his own level; the rest (objects') where
	// they were, before or after those.
	bool taught = false;
	for (i = 0; i < 32; ++i) {
		bool ofClass = false;
		for (j = 0; j < 16; ++j) {
			ofClass |= list[i] && (list[i] & 0x3FFF) == _gsFormIn16(teach + j * 4);
		}
		if (!ofClass) {
			if (list[i] && n < 32) {
				h->list[n++] = list[i];
			}
		} else if (!taught) {
			taught = true;
			for (j = 0; j < 16; ++j) {
				if (_gsFormIn16(teach + j * 4) && _gsFormIn16(teach + j * 4 + 2) <= h->was[0xF] && n < 32) {
					h->list[n++] = (list[i] & ~0x3FFF) | _gsFormIn16(teach + j * 4);
				}
			}
		}
	}
	_gsFormList(r, h);
}

static bool _gsFormFoesUp(struct GBA* gba) {
	uint32_t units;
	memcpy(&units, (const uint8_t*) gba->memory.iwram + 0xD8, 4);
	if ((units >> 24) != 2 || (units & 0xFFFFFF) + 6 * GS_TEAM_RECORD > 0x40000) {
		return false;
	}
	const uint8_t* u = (const uint8_t*) gba->memory.wram + (units & 0x3FFFF);
	int i;
	for (i = 0; i < 6; ++i, u += GS_TEAM_RECORD) {
		if (u[0] && _gsFormIn16(u + 0x34) && _gsFormIn16(u + 0x38)) {
			return true;
		}
	}
	return false;
}

static void _gsFormUpdate(struct mGUIRunner* runner) {
	static int field = 0, commands = 0;
	static bool won = false; // since the last field: the enemies' records are no longer to be trusted
	int c;
	bool any = false;
	if (runner->core->platform(runner->core) != mPLATFORM_GBA || !gsL.gs2 || !gsLeaderOk || !gsFormFoes) {
		return;
	}
	struct GBA* gba = runner->core->board;
	const bool battle = (gba->memory.io[0] & 7) == 1;
	field = battle ? 0 : field + 1;
	commands = battle && ((const uint8_t*) gba->memory.wram)[gsUiGame.phase] == 2 ? commands + 1 : 0;
	won = won && field < 20;
	for (c = 0; c < GS_LEADER_CHARS; ++c) {
		any |= gsForms.hero[c].on || (gsSkin[c] && gsSkinMode && gsSkins[gsSkin[c]].foe);
	}
	if (!any || (!battle && field < 20)) {
		return; // (an animation may leave the battle's mode for a moment)
	}
	// The game uses the enemies' memory again once they are down: after that
	// only a turn's commands say there is a fight (the enemy list's).
	const bool up = battle && _gsFormFoesUp(gba);
	const bool fight = up && (!won || commands > 30);
	won = battle && !fight && (won || !up);
#ifdef GS_PERF_LOG
	static bool wasUp = false;
	if (up != wasUp) {
		wasUp = up;
		FILE* f = fopen("sdmc:/3ds/mgba/forms.log", "a");
		uint32_t units;
		memcpy(&units, (const uint8_t*) gba->memory.iwram + 0xD8, 4);
		if (f) {
			fprintf(f, "%d: foes %s at %08lX, mode %d phase %d:", gsPgoAt, up ? "up" : "down", (unsigned long) units, gba->memory.io[0] & 7,
			        ((const uint8_t*) gba->memory.wram)[gsUiGame.phase]);
			for (c = 0; c < 6 && (units >> 24) == 2 && (units & 0xFFFFFF) < 0x3E000; ++c) {
				const uint8_t* u = (const uint8_t*) gba->memory.wram + (units & 0x3FFFF) + c * GS_TEAM_RECORD;
				fprintf(f, " %.10s %u/%u", u[0] >= 32 ? (const char*) u : "-", (unsigned) _gsFormIn16(u + 0x38), (unsigned) _gsFormIn16(u + 0x34));
			}
			fputs("\n", f);
			fclose(f);
		}
	}
	if (field == 20 || field == 600) {
		for (c = 0; c < GS_LEADER_CHARS; ++c) {
			if (gsSkin[c]) {
				_gsFormLog(gba, c, "field");
			}
		}
	}
#endif
	const uint8_t joined = ((const uint8_t*) gba->memory.wram)[GS_TEAM_FLAGS];
	for (c = 0; c < GS_LEADER_CHARS; ++c) {
		struct GSFormHero* h = &gsForms.hero[c];
		if (h->on && strncmp((const char*) _gsTeamRecord(gba, c), gsSkins[h->skin].name, 14)) {
			h->on = 0; // a reset, a save loaded, another game: not the record it was put in
		}
		const int skin = fight && gsSkinOk && gsSkinMode && ((joined >> c) & 1) && gsSkins[gsSkin[c]].foe ? gsSkin[c] : 0;
		if (h->on && (h->skin != skin || h->mode != gsSkinMode)) {
			_gsFormUndo(gba, c);
		}
		if (skin && !h->on) {
			_gsFormApply(gba, c, skin, gsSkinMode);
		} else if (h->on) {
			_gsFormRebuilt(gba, c);
		}
	}
}

// Save states (src/core/serialize.c): what to put in one, and what came.
size_t gsStateExtraSave(const void** data) {
	int c;
	for (c = 0; c < GS_LEADER_CHARS; ++c) {
		if (gsForms.hero[c].on) {
			memcpy(gsForms.tag, "GSF1", 4);
			*data = &gsForms;
			return sizeof(gsForms);
		}
	}
	return 0;
}

void gsStateExtraLoad(const void* data, size_t size) {
	memset(&gsForms, 0, sizeof(gsForms));
	if (data && size == sizeof(gsForms) && !memcmp(data, "GSF1", 4)) {
		memcpy(&gsForms, data, size);
		int c;
		for (c = 0; c < GS_LEADER_CHARS; ++c) {
			struct GSFormHero* h = &gsForms.hero[c];
			if (h->skin >= GS_SKINS || h->moves > GS_FORM_MOVES) {
				h->on = 0;
			}
		}
	}
}

static void _gsTeamPath(struct GBA* gba, char* path, size_t len) {
	snprintf(path, len, "sdmc:/3ds/mgba/team_%.4s.txt", (const char*) gba->memory.rom + 0xAC);
}

static void _gsTeamRead(struct GBA* gba) {
	const uint8_t* ew = (const uint8_t*) gba->memory.wram;
	int c, i;
	gsTeamValid = 0;
	memcpy(gsTeamSkin, gsSkin, sizeof(gsTeamSkin));
	gsTeamMode = gsSkinMode;
	for (c = 0; c < GS_LEADER_CHARS; ++c) {
		const uint8_t* r = _gsTeamRecord(gba, c);
		if (r[0] >= 0x20 && r[0xF] >= 1 && r[0xF] <= 99 && (r[0x34] | r[0x35])) {
			gsTeamValid |= 1 << c;
		}
	}
	// The order's list isn't cleared behind the last one.
	uint8_t left = ew[GS_TEAM_FLAGS] & gsTeamValid;
	gsTeamCount = 0;
	for (i = 0; i < GS_LEADER_CHARS && left; ++i) {
		c = ew[gsL.party + i];
		if (c < GS_LEADER_CHARS && (left >> c) & 1) {
			gsTeamPick[gsTeamCount++] = c;
			left &= ~(1 << c);
		}
	}
	char path[64];
	_gsTeamPath(gba, path, sizeof(path));
	FILE* f = fopen(path, "r");
	gsTeamChanged = false;
	if (f) {
		unsigned set, was, o[GS_LEADER_CHARS];
		gsTeamChanged = fscanf(f, "%x %x %x %x %x %x %x %x %x %x", &set, &was, &o[0], &o[1], &o[2], &o[3], &o[4], &o[5], &o[6], &o[7]) == 10;
		fclose(f);
		if (gsTeamChanged) {
			gsTeamSet = set;
			gsTeamWas[0] = was;
			for (i = 0; i < GS_LEADER_CHARS; ++i) {
				gsTeamWas[1 + i] = o[i];
			}
		}
	}
}

static void _gsTeamPut(struct GBA* gba, uint8_t flags, const uint8_t* order, int n) {
	uint8_t* ew = (uint8_t*) gba->memory.wram;
	ew[GS_TEAM_FLAGS] = flags;
	int i;
	for (i = 0; i < GS_LEADER_CHARS; ++i) {
		ew[gsL.party + i] = i < n ? order[i] : 0;
	}
}

static void _gsTeamApply(struct GBA* gba) {
	const uint8_t* ew = (const uint8_t*) gba->memory.wram;
	uint8_t flags = 0;
	int i;
	for (i = 0; i < gsTeamCount; ++i) {
		flags |= 1 << gsTeamPick[i];
	}
	uint8_t now = ew[GS_TEAM_FLAGS];
	if (flags == now && !memcmp(ew + gsL.party, gsTeamPick, gsTeamCount)) {
		return;
	}
	if (gsTeamChanged) {
		// The story's own changes since then.
		gsTeamWas[0] = (gsTeamWas[0] | (now & ~gsTeamSet)) & ~(gsTeamSet & ~now);
	} else {
		gsTeamWas[0] = now;
		memcpy(gsTeamWas + 1, ew + gsL.party, GS_LEADER_CHARS);
	}
	char path[64];
	_gsTeamPath(gba, path, sizeof(path));
	FILE* f = fopen(path, "w");
	if (!f) {
		return; // no way back: no change
	}
	int put = fprintf(f, "%x %x", flags, gsTeamWas[0]);
	for (i = 0; i < GS_LEADER_CHARS && put > 0; ++i) {
		put = fprintf(f, " %x", gsTeamWas[1 + i]);
	}
	if (fclose(f) || put <= 0) {
		return;
	}
	gsTeamSet = flags;
	gsTeamChanged = true;
	_gsTeamPut(gba, flags, gsTeamPick, gsTeamCount);
}

static void _gsTeamRestore(struct GBA* gba) {
	uint8_t now = ((const uint8_t*) gba->memory.wram)[GS_TEAM_FLAGS];
	uint8_t flags = ((gsTeamWas[0] | (now & ~gsTeamSet)) & ~(gsTeamSet & ~now)) & gsTeamValid;
	if (!gsTeamChanged || !flags) {
		return;
	}
	uint8_t order[GS_LEADER_CHARS], left = flags;
	int i, n = 0;
	for (i = 0; i < 2 * GS_LEADER_CHARS; ++i) {
		int c = i < GS_LEADER_CHARS ? gsTeamWas[1 + i] : i - GS_LEADER_CHARS;
		if (c < GS_LEADER_CHARS && (left >> c) & 1) {
			order[n++] = c;
			left &= ~(1 << c);
		}
	}
	_gsTeamPut(gba, flags, order, n);
	char path[64];
	_gsTeamPath(gba, path, sizeof(path));
	remove(path);
	gsTeamChanged = false;
}

static void _gsTeamSkins(struct GBA* gba, const uint8_t* skins) {
	static const uint8_t none[GS_LEADER_CHARS];
	skins = skins ? skins : none;
	if (gsSkinOk && (memcmp(gsSkin, skins, sizeof(gsSkin)) || gsSkinMode != gsTeamMode)) {
		gsSkinMode = gsTeamMode;
		memcpy(gsSkin, skins, sizeof(gsSkin));
		_gsSkinSave(gba);
		_gsSkinBattle(gba);
	}
}

static bool _gsTeamAnySkin(void) {
	int c;
	for (c = 0; c < GS_LEADER_CHARS; ++c) {
		if (gsSkin[c]) {
			return true;
		}
	}
	return false;
}

static void _gsTeamToggle(int c) {
	int i;
	for (i = 0; i < gsTeamCount && gsTeamPick[i] != c; ++i) {
	}
	if (i == gsTeamCount) {
		if (((gsTeamValid >> c) & 1) && gsTeamCount < (gsL.gs2 ? GS_LEADER_CHARS : 4)) {
			gsTeamPick[gsTeamCount++] = c;
		}
	} else {
		--gsTeamCount;
		memmove(&gsTeamPick[i], &gsTeamPick[i + 1], gsTeamCount - i);
	}
}

static bool gsTeamContains(int x, int y) {
	return gsTeamShown && x >= GS_TEAM_X && y >= GS_TEAM_Y && y < GS_TEAM_Y + 26;
}

#define GS_TEAM_CELL_W 154
#define GS_TEAM_CELL_H 42
#define GS_TEAM_TOP 28
#define GS_TEAM_BUTTONS 204

static void _gsTeamUpdate(struct mGUIRunner* runner) {
	gsTeamShown = false;
	if (!(hidKeysHeld() & KEY_TOUCH)) {
		gsTeamTouch = false;
	}
	if (runner->core->platform(runner->core) != mPLATFORM_GBA || !gsUiGame.on || !gsEncCounter || !gsExtrasOn || !gsLeaderOk) {
		gsTeamOpen = false;
		return;
	}
	struct GBA* gba = runner->core->board;
	const uint8_t* ew = (const uint8_t*) gba->memory.wram;
#ifdef GS_PERF_LOG
	extern void gsTeamScript(struct GBA*);
	gsTeamScript(gba);
	{
		// pgo_state.txt, "<frame>": a save state made in slot 9 then.
		static int at = -1;
		if (at < 0) {
			FILE* f = fopen("sdmc:/3ds/mgba/pgo_state.txt", "r");
			at = 0;
			if (f) {
				fscanf(f, "%d", &at);
				fclose(f);
			}
		}
		if (at && gsPgoAt == at) {
			mCoreSaveState(runner->core, 9, SAVESTATE_SCREENSHOT | SAVESTATE_SAVEDATA | SAVESTATE_CHEATS | SAVESTATE_RTC | SAVESTATE_METADATA);
		}
	}
#endif
	const bool battle = (gba->memory.io[0] & 7) == 1;
	// In a battle, while it takes commands and none of its lists is up.
	const bool commands = battle && gsSkinOk && ew[gsUiGame.phase] == 2 && gsFrameReq.layout != 3 && !gsFoeWalk;
	if (!gsTeamOpen) {
		gsTeamBattle = battle;
		gsTeamShown = battle ? commands && gsRewShown : gsEncButton && !ew[gsUiGame.menu];
		if (gsPickFirst && gsTeamContains(gsPickX, gsPickY)) {
			_gsTeamRead(gba);
			gsTeamOpen = gsTeamCount;
			gsTeamShown = false;
		}
		return;
	}
	if (battle != gsTeamBattle || (battle && !commands) || ew[gsUiGame.menu] || (ew[gsUiGame.mapId] | (ew[gsUiGame.mapId + 1] << 8)) < 2) {
		gsTeamOpen = false; // a battle, a menu or the title came up
		return;
	}
	if (!gsPickFire) {
		return;
	}
	const int row = (gsPickY - GS_TEAM_TOP) / (GS_TEAM_CELL_H + 2);
	const bool cell = gsPickY >= GS_TEAM_TOP && row < 4;
	const int c = row * 2 + gsPickX / 160;
	if (cell && gsSkinOk && ((gsTeamValid >> c) & 1) && (gsPickY - GS_TEAM_TOP) % (GS_TEAM_CELL_H + 2) >= 21) {
		// The cell's lower half: another skin, back or on.
		gsTeamSkin[c] = (gsTeamSkin[c] + (gsPickX % 160 < 80 ? GS_SKINS - 1 : 1)) % GS_SKINS;
		return;
	}
	if (!gsPickFirst) {
		return;
	}
	if (gsPickY < GS_TEAM_TOP && gsFormFoes) {
		gsTeamMode = (gsTeamMode + 1) % 3;
	} else if (gsPickY >= GS_TEAM_BUTTONS) {
		int button = gsPickX / 107;
		if (button == 0 && ((gsTeamChanged && !battle) || _gsTeamAnySkin())) {
			if (!battle) {
				_gsTeamRestore(gba);
			}
			_gsTeamSkins(gba, NULL);
		} else if (button == 2 && gsTeamCount) {
			if (!battle) {
				_gsTeamApply(gba);
			}
			_gsTeamSkins(gba, gsTeamSkin);
		} else if (button != 1) {
			return;
		}
		gsTeamOpen = false;
		gsTeamTouch = true;
	} else if (cell && !battle) {
		_gsTeamToggle(c);
	}
}

#ifdef GS_PERF_LOG
// Scripted (sdmc:/3ds/mgba/pgo_team.txt, "<characters> <frame to restore> <skins...>"):
// the panel opens at frame 60, the characters go in at 120, Done at 300.
// pgo_moves.txt, "<ability in hex> x3": the only one of characters 4, 5 and 6 in
// a battle's state; forms.log says when the phase (2 commands, 1 actions) changes.
static void gsMovesScript(struct GBA* gba) {
	static int state = -1, was = -1;
	static unsigned move[3];
	int i;
	if (state < 0) {
		FILE* f = fopen("sdmc:/3ds/mgba/pgo_moves.txt", "r");
		state = f && fscanf(f, "%x %x %x", &move[0], &move[1], &move[2]) == 3;
		if (f) {
			fclose(f);
		}
	}
	if (!state || (gba->memory.io[0] & 7) != 1) {
		return;
	}
	if (state == 1 && gsPgoAt > 60) {
		state = 2;
		for (i = 0; i < 3; ++i) {
			uint8_t* r = _gsTeamRecord(gba, 4 + i);
			memset(r + 0x58, 0, 32 * 4);
			_gsFormOut16(r + 0x58, 0x8000 | move[i]);
		}
	}
	const int phase = ((const uint8_t*) gba->memory.wram)[gsUiGame.phase];
	if (phase != was) {
		was = phase;
		FILE* f = fopen("sdmc:/3ds/mgba/forms.log", "a");
		if (f) {
			fprintf(f, "%d: phase %d\n", gsPgoAt, phase);
			fclose(f);
		}
	}
}

void gsTeamScript(struct GBA* gba) {
	gsMovesScript(gba);
	static char want[16];
	static uint8_t skins[GS_LEADER_CHARS];
	static int scriptMode = 0;
	static int back = 0, at = -1;
	if (at < 0) {
		FILE* f = fopen("sdmc:/3ds/mgba/pgo_team.txt", "r");
		if (f) {
			fscanf(f, "%15s %d", want, &back);
			int c, skin;
			for (c = 0; c < GS_LEADER_CHARS && fscanf(f, "%d", &skin) == 1; ++c) {
				skins[c] = skin >= 0 && skin < GS_SKINS ? skin : 0;
			}
			if (fscanf(f, "%d", &gsTeamMode) != 1) {
				gsTeamMode = 0;
			}
			scriptMode = gsTeamMode;
			fclose(f);
		}
		at = 0;
	}
	if (!want[0]) {
		return;
	}
	if ((gba->memory.io[0] & 7) == 1 && gsPgoAt > 60) {
		gsTeamMode = scriptMode;
		if (gsPgoAt < 400) {
			_gsTeamSkins(gba, skins); // a battle's state
		} else if (back < 0 && gsPgoAt == 400) {
			_gsTeamRead(gba); // the panel in a battle, to look at it
			gsTeamOpen = gsTeamBattle = true;
		} else if (back < 0 && gsPgoAt == 700) {
			gsTeamSkin[4] = 23; // and used
			gsTeamMode = 2;
			_gsTeamSkins(gba, gsTeamSkin);
			gsTeamOpen = false;
		}
	}
	if (!gsEncTracking) {
		return;
	}
	++at;
	if (at == 60 || (back > 0 && at == back)) {
		_gsTeamRead(gba);
		gsTeamOpen = true;
	} else if (at == 120) {
		gsTeamCount = 0;
		const char* c;
		for (c = want; *c; ++c) {
			_gsTeamToggle((*c - '0') & 7);
		}
		memcpy(gsTeamSkin, skins, sizeof(gsTeamSkin));
		gsTeamMode = scriptMode;
	} else if (at == 300) {
		_gsTeamApply(gba);
		_gsTeamSkins(gba, gsTeamSkin);
		gsTeamOpen = false;
	} else if (back > 0 && at == back + 120) {
		_gsTeamRestore(gba);
		_gsTeamSkins(gba, NULL);
		gsTeamOpen = false;
	}
}
#endif

static void _gsTeamRect(u32 color, int x, int y, int w, int h) {
	static C3D_Tex white;
	static bool ready = false;
	if (!ready) {
		if (!C3D_TexInit(&white, 8, 8, GPU_RGBA5551)) {
			return;
		}
		memset(white.data, 0xFF, white.size);
		C3D_TexFlush(&white);
		ready = true;
	}
	ctrActivateTexture(&white);
	ctrAddRectEx(color, x, y, w, h, 2, 2, 4, 4, 0);
}

// The lists' names as shown: with their accents (Latin-1) in Spanish, or in
// English for the English games. A name with neither is the same in both; the
// "GS1: " and " (GS1)" around one stay.
static const char* _gsShown(const char* name) {
	static const struct { const char* name; const char* spanish; const char* english; } words[] = {
	{ "la del juego", NULL, "the game's" },
	{ "los del juego", NULL, "the game's" },
	{ "el del juego", NULL, "the game's" },
	{ "Sin adeptos", NULL, "No Adepts" },
	{ "Jefe", NULL, "Boss" },
	{ "Dragones", NULL, "Dragons" },
	{ "Vs. (cable)", NULL, "Link battle" },
	{ "Barco", NULL, "Ship" },
	{ "Agatio y Karst", NULL, "Agatio and Karst" },
	{ "Saturos y Menardi", NULL, "Saturos and Menardi" },
	{ "Dragon Fusion", "Drag\363n Fusi\363n", "Fusion Dragon" },
	{ "Mapa", NULL, "World map" },
	{ "Mapa (GS2, 2)", NULL, "World map (GS2, 2)" },
	{ "Mar de Karagol", NULL, "Karagol Sea" },
	{ "Rituales", NULL, "Rituals" },
	{ "Islas Apojii", NULL, "Apojii Islands" },
	{ "Islas", NULL, "Islands" },
	{ "Fiesta de Izumo", NULL, "Izumo festival" },
	{ "Aldea de chamanes", NULL, "Shaman Village" },
	{ "Mar del Tiempo", NULL, "Sea of Time" },
	{ "Templo Kandoreano", NULL, "Kandorean Temple" },
	{ "Cavernas", NULL, "Caverns" },
	{ "Catacumbas de Madra", NULL, "Madra Catacombs" },
	{ "Roca de aire", NULL, "Air's Rock" },
	{ "Roca de agua", NULL, "Aqua Rock" },
	{ "Roca Gaia", NULL, "Gaia Rock" },
	{ "Estatua de Gabomba", NULL, "Gabomba Statue" },
	{ "Pantano Taopo", NULL, "Taopo Swamp" },
	{ "Ruinas de Ankohl", NULL, "Ankohl Ruins" },
	{ "Torre de Tundaria", NULL, "Tundaria Tower" },
	{ "Faro de Jupiter", "Faro de J\372piter", "Jupiter Lighthouse" },
	{ "Roca de magma", NULL, "Magma Rock" },
	{ "Faro de Marte", NULL, "Mars Lighthouse" },
	{ "Aldea", NULL, "Village" },
	{ "Pueblo", NULL, "Town" },
	{ "Pueblo inquieto", NULL, "Uneasy town" },
	{ "Aldea remota", NULL, "Remote village" },
	{ "Puerto", NULL, "Harbor" },
	{ "Palacio", NULL, "Palace" },
	{ "Templo", NULL, "Temple" },
	{ "Tristeza", NULL, "Sorrow" },
	{ "Prueba tu suerte", NULL, "Try your luck" },
	{ "Coliseo", NULL, "Colosseum" },
	{ "Carrera de Colosso", NULL, "Colosso race" },
	{ "Sanctasanctorum", "Sanctasanct\363rum", "Sol Sanctum" },
	{ "Bosque", NULL, "Forest" },
	{ "Cueva", NULL, "Cave" },
	{ "Mazmorra", NULL, "Dungeon" },
	{ "Desierto", NULL, "Desert" },
	{ "Faro de Babi", NULL, "Babi Lighthouse" },
	{ "Laberinto", NULL, "Maze" },
	{ "Tema de Babi", NULL, "Babi's theme" },
	{ "Faro de Mercurio", NULL, "Mercury Lighthouse" },
	{ "Faro de Venus", NULL, "Venus Lighthouse" },
	{ "Estrellas elementales", NULL, "Elemental Stars" },
	{ "Campo", NULL, "Field" },
	{ "Arboleda", NULL, "Grove" },
	{ "Rocas", NULL, "Rocks" },
	{ "Palmeras", NULL, "Palm trees" },
	{ "Canon", "Ca\361\363n", "Canyon" },
	{ "Tierra rosada", NULL, "Pink earth" },
	{ "Tierra rosada 2", NULL, "Pink earth 2" },
	{ "Montana", "Monta\361a", "Mountain" },
	{ "Desfiladero", NULL, "Gorge" },
	{ "Rocas rojas", NULL, "Red rocks" },
	{ "Laguna", NULL, "Lagoon" },
	{ "Cascadas", NULL, "Waterfalls" },
	{ "Playa", NULL, "Beach" },
	{ "Nieve", NULL, "Snow" },
	{ "Ventisca", NULL, "Blizzard" },
	{ "Nieve descartada", NULL, "Unused snow" },
	{ "Cueva con agua", NULL, "Cave with water" },
	{ "Cueva azul", NULL, "Blue cave" },
	{ "Cueva de lava", NULL, "Lava cave" },
	{ "Cueva verde", NULL, "Green cave" },
	{ "Cueva morada", NULL, "Purple cave" },
	{ "Bodega", NULL, "Hold" },
	{ "Cubierta", NULL, "Deck" },
	{ "Engranajes", NULL, "Gears" },
	{ "Ruinas", NULL, "Ruins" },
	{ "Templo dorado", NULL, "Golden temple" },
	{ "Ruinas con agua", NULL, "Ruins with water" },
	{ "Ruinas verdes", NULL, "Green ruins" },
	{ "Templo de lava", NULL, "Lava temple" },
	{ "Piramides", "Pir\341mides", "Pyramids" },
	{ "Faro morado", NULL, "Purple lighthouse" },
	{ "Torre morada", NULL, "Purple tower" },
	{ "Torre naranja", NULL, "Orange tower" },
	{ "Cima de dragones", NULL, "Dragons' summit" },
	{ "Cima de dragones 2", NULL, "Dragons' summit 2" },
	{ "Faro helado", NULL, "Frozen lighthouse" },
	{ "Orbe morado", NULL, "Purple orb" },
	{ "Boca de dragon", "Boca de drag\363n", "Dragon's mouth" },
	{ "Dragon rojo", "Drag\363n rojo", "Red dragon" },
	{ "Dragon helado", "Drag\363n helado", "Ice dragon" },
	{ "Mar morado", NULL, "Purple sea" },
	{ "Arena", NULL, "Sand" },
	{ "Selva", NULL, "Jungle" },
	{ "Claro", NULL, "Clearing" },
	{ "Bosque viejo", NULL, "Old forest" },
	{ "Bosque maldito", NULL, "Cursed forest" },
	{ "Desierto 2", NULL, "Desert 2" },
	{ "Cueva de aranas", "Cueva de ara\361as", "Spider cave" },
	{ "Cueva 2", NULL, "Cave 2" },
	{ "Mina", NULL, "Mine" },
	{ "Orbe azul", NULL, "Blue orb" },
	{ "Cima (fuego)", NULL, "Summit (fire)" },
	{ "Cima", NULL, "Summit" },
	{ "Almacen", "Almac\351n", "Storehouse" },
	{ "Barco 2", NULL, "Ship 2" },
	{ "Cielo morado", NULL, "Purple sky" },
	{ "Atardecer", NULL, "Sunset" },
	{ "Sol", NULL, "Sun" },
	{ "Dunas", NULL, "Dunes" },
	{ "Tormenta", NULL, "Storm" },
	{ "Mundo", NULL, "World" },
	{ "Espacio", NULL, "Space" },
	{ "Atmosfera", "Atm\363sfera", "Atmosphere" },
	{ "Luna", NULL, "Moon" },
	{ "Pradera", NULL, "Meadow" },
	{ "Aldea con lluvia", NULL, "Village in the rain" },
	{ "Cueva con lago", NULL, "Cave with a lake" },
	{ "Rey Escorpion", "Rey Escorpi\363n", "King Scorpion" },
	{ "Serpiente", NULL, "Serpent" },
	{ "Moapa y caballeros", NULL, "Moapa and Knights" },
	{ "Karst y Agatio", NULL, "Karst and Agatio" },
	{ "Dragones de fuego", NULL, "Flame Dragons" },
	{ "Simio asesino", NULL, "Killer Ape" },
	{ "Estatua de Hydros", NULL, "Hydros Statue" },
	{ "Manticora", "Mant\355cora", "Manticore" },
	{ "Lagarto de tormenta", NULL, "Storm Lizard" },
	{ "Lagarto de tempestad", NULL, "Tempest Lizard" },
	{ "Grifos", NULL, "Gryphons" },
	{ "Rey lagarto", NULL, "Lizard King" },
	{ "Quimeras", NULL, "Chimeras" },
	{ "Cerberos", NULL, "Cerebuses" },
	{ "sin disfraz", NULL, "no costume" },
	{ "Caballero", NULL, "Knight" },
	{ "Asesino", NULL, "Assassin" },
	{ "Armadura", NULL, "Living Armor" },
	{ "Espectro", NULL, "Ghost Army" },
	{ "Sirena", NULL, "Siren" },
	{ "Arpia", "Arp\355a", "Harpy" },
	{ "Minotauro", NULL, "Minotaurus" },
	{ "Hombre lobo", NULL, "Wolfkin" },
	{ "Lagarto", NULL, "Lizard Man" },
	{ "Gargola", "G\341rgola", "Gargoyle" },
	{ "Golem", "G\363lem", "Golem" },
	{ "Esqueleto", NULL, "Skeleton" },
	{ "Momia", NULL, "Foul Mummy" },
	{ "Goblin", NULL, "Mini-Goblin" },
	{ "Quimera", NULL, "Chimera" },
	{ "Cerbero", NULL, "Cerberus" },
	{ "Fenix", "F\351nix", "Phoenix" },
	{ "Dragon azul", "Drag\363n azul", "Blue Dragon" },
	{ "Bestia roja", NULL, "Red beast" },
	{ "Hombre bestia", NULL, "Beastman" },
	{ "Raton", "Rat\363n", "Mouse" },
	{ "Sabio", NULL, "Wise man" },
	{ "Guerrero rojo", NULL, "Red warrior" },
	{ "Guardia", NULL, "Guard" },
	{ "Dama azul", NULL, "Blue lady" },
	{ "Bailarina", NULL, "Dancer" },
	{ "Cocinero", NULL, "Cook" },
	{ "Marinero", NULL, "Sailor" },
	{ "Minero", NULL, "Miner" },
	{ "Anciano", NULL, "Old man" },
	{ "Enmascarado", NULL, "Masked man" },
	{ "Turbante rojo", NULL, "Red turban" },
	};
	static char shown[48];
	size_t skip = strncmp(name, "GS1: ", 5) ? 0 : 5;
	size_t len = strlen(name);
	unsigned i, pass;
	for (pass = 0; pass < 2; ++pass) {
		for (i = 0; i < sizeof(words) / sizeof(*words); ++i) {
			if (strlen(words[i].name) == len - skip && !memcmp(words[i].name, name + skip, len - skip)) {
				const char* to = gsUiEnglish ? words[i].english : words[i].spanish;
				if (!to) {
					return name;
				}
				snprintf(shown, sizeof(shown), "%.*s%s%s", (int) skip, name, to, name + len);
				return shown;
			}
		}
		if (pass || len < 7 || strncmp(name + len - 6, " (GS", 4)) {
			break;
		}
		// Without its game.
		len -= 6;
	}
	return name;
}

static void _gsTeamDraw(struct mGUIRunner* runner) {
	unsigned gsFontWidthLatin1(const struct GUIFont* font, const char* text);
	struct GUIFont* font = runner->params.font;
	struct GBA* gba = runner->core->board;
	C3D_FrameDrawOn(bottomScreen);
	ctrSetViewportSize(320, 240, true);
	_gsTeamRect(0xF0281810, 0, 0, 320, 240);
	if (gsFormFoes) {
		_gsTeamRect(0xFF704060, 4, 2, 312, 23);
	}
	int c, i;
	uint8_t at[GS_LEADER_CHARS] = { 0 };
	for (i = 0; i < gsTeamCount; ++i) {
		at[gsTeamPick[i]] = i + 1;
	}
	for (c = 0; c < GS_LEADER_CHARS; ++c) {
		if ((gsTeamValid >> c) & 1) {
			// Fighting, waiting, out.
			u32 color = !at[c] ? 0xFF403830 : at[c] <= 4 ? 0xFF307830 : 0xFF905020;
			_gsTeamRect(color, 4 + (c & 1) * 158, GS_TEAM_TOP + (c >> 1) * (GS_TEAM_CELL_H + 2), GS_TEAM_CELL_W, GS_TEAM_CELL_H);
		}
	}
	const bool can[3] = { (gsTeamChanged && !gsTeamBattle) || _gsTeamAnySkin(), true, gsTeamCount > 0 };
	for (i = 0; i < 3; ++i) {
		_gsTeamRect(can[i] ? 0xFF806040 : 0xFF403830, 4 + i * 106, GS_TEAM_BUTTONS + 2, 100, 32);
	}
	for (c = 0; c < GS_LEADER_CHARS; ++c) {
		if (!((gsTeamValid >> c) & 1)) {
			continue;
		}
		const uint8_t* r = gsForms.hero[c].on ? gsForms.hero[c].was : _gsTeamRecord(gba, c);
		int x = 4 + (c & 1) * 158, y = GS_TEAM_TOP + (c >> 1) * (GS_TEAM_CELL_H + 2) + (gsSkinOk ? 18 : 28);
		char text[16];
		u32 color = at[c] ? 0xFFFFFFFF : 0xFFA0A0A0;
		if (at[c]) {
			snprintf(text, sizeof(text), "%d", at[c]);
			gsFontPrintOutlined(font, x + 20, y, 0xFF000000, 0xFF30D0FF, text);
		}
		memcpy(text, r, 15);
		text[15] = '\0';
		gsFontPrintOutlined(font, x + 28 + gsFontWidthLatin1(font, text), y, 0xFF000000, color, text);
		snprintf(text, sizeof(text), gsUiEnglish ? "Lv%d" : "Nv%d", r[0xF]);
		gsFontPrintOutlined(font, x + GS_TEAM_CELL_W - 6, y, 0xFF000000, color, text);
		if (gsSkinOk) {
			char skin[32];
			snprintf(skin, sizeof(skin), "< %s >", _gsShown(gsSkins[gsTeamSkin[c]].name));
			gsFontPrintOutlined(font, x + (GS_TEAM_CELL_W + gsFontWidthLatin1(font, skin)) / 2, y + 20, 0xFF000000,
			                    gsTeamSkin[c] ? 0xFFFF90FF : 0xFFA0A0A0, skin);
		}
	}
	static const char* const buttons2[2][3] = { { "Original", "Cancelar", "Listo" }, { "Original", "Cancel", "Done" } };
	const char* const* buttons = buttons2[gsUiEnglish];
	for (i = 0; i < 3; ++i) {
		gsFontPrintOutlined(font, 54 + i * 106 + gsFontWidthLatin1(font, buttons[i]) / 2, GS_TEAM_BUTTONS + 25, 0xFF000000,
		                    can[i] ? 0xFFFFFFFF : 0xFF808080, buttons[i]);
	}
	static const char* const modes[2][3] = {
		{ "< Modo: solo dibujo >", "< Modo: equilibrado >", "< Modo: completo >" },
		{ "< Mode: looks only >", "< Mode: balanced >", "< Mode: full >" },
	};
	static const char* const titles[2][2] = {
		{ "Toca en orden (hasta 4)", "Toca en orden: 4 pelean" },
		{ "Touch in order (up to 4)", "Touch in order: 4 fight" },
	};
	const char* title = gsFormFoes ? modes[gsUiEnglish][gsTeamMode] : titles[gsUiEnglish][gsL.gs2 ? 1 : 0];
	gsFontPrintOutlined(font, 160 + gsFontWidthLatin1(font, title) / 2, 20, 0xFF000000, 0xFFFFFFFF, title);
	ctrFlushBatch();
}

static void _prepareForFrame(struct mGUIRunner* runner) {
	_gsLeaderUpdate(runner);
	_gsXferUpdate(runner);
	_gsEncUpdate(runner);
	_gsPickUpdate();
	_gsTeamUpdate(runner);
	_gsFormUpdate(runner);
	_gsFoeUpdate(runner);
	_gsBackdropUpdate(runner);
	_gsBgmUpdate(runner);
	gsTopFrozen = false;
	activeOutputTexture ^= 1;
	if (gsUiGame.on && (gsUiFieldStyle || gsUiBattleStyle)) {
		// Windows to the bottom screen. Outside battle: not on the map screen
		// (R: mode 0, BG0 + BG1 only, BG1CNT 0x0682); menus (0x02030172 set)
		// with field style 2 or 3, dialogs with 1 or 2. In battle (mode 1)
		// only some lines:
		// the HUD (y < 32) and the bottom panel (y >= 119: commands,
		// portrait, messages), the latter only in the command phase
		// (0x02030003 == 2; 1 while actions and their messages play) unless
		// battle style 2; the target cursor and names in between stay up.
		struct GBA* gba = runner->core->board;
		const uint8_t* ew = (const uint8_t*) gba->memory.wram;
		const uint16_t* io = gba->memory.io;
		int mode = io[0] & 7;
		bool mapScreen = mode == 0 && (io[0] & 0xF00) == 0x300 && io[5] == gsUiGame.mapCnt;
		bool menu = ew[gsUiGame.menu];
		gsUiMenuFlagNow = ew[gsUiGame.menu];
		uint8_t layout = 0;
		if (mode == 1) {
			bool commands = gsUiGame.phase && ew[gsUiGame.phase] == 2;
			layout = 1 + (gsUiBattleStyle == 2 || commands);
			// A command page with windows across the middle too (the
			// Psynergy / Djinn / item lists and their description) goes
			// down whole: more than a target's name there (~6 cells of the
			// 330 between the HUD and the panel).
			if (commands && _bg0Covered(gba, 4, 15, 60) > 60) {
				layout = 3;
			}
		}
		gsFrameReq.layout = layout;
		gsFrameReq.battleAll = gsUiBattleStyle == 2;
		gsFrameReq.withBg1 = mode == 1;
		// Outside battle the renderer splits only while one of the game's
		// windows is up, and moves only the sprites over one: a Psynergy
		// cast on the map (Move's hand, its effect on BG0) uses the same
		// priority-0 sprites and BG0 and must stay on top.
		gsFrameReq.needWindow = mode != 1;
		gsFrameReq.objsByWindow = mode != 1 && !menu;
		// The menu flag is read again at the frame's line 0 (gsFrameLatchEncode).
		gsFrameReq.gameRam = ew;
		gsFrameReq.menuOff = gsUiGame.menu;
		gsFrameReq.phaseOff = gsUiGame.phase;
		gsFrameReq.mapIdOff = gsUiGame.mapId;
		gsFrameReq.fieldMode = gsUiFieldStyle;
		gsFrameReq.mapScreen = mapScreen;
		if (mode == 1) {
			gsFrameReq.split = gsUiBattleStyle != 0;
		} else {
			gsFrameReq.split = gsUiFieldStyle && !mapScreen && (menu ? gsUiFieldStyle >= 2 : gsUiFieldStyle <= 2);
		}
		// The first frame out after the menu opened that was rendered with
		// the UI split (so nothing of the menu on it; the people still
		// shown: the game hides them only on its full-screen pages): the
		// latest finished one. Kept while the flag drops for a few frames:
		// La Edad Perdida clears it for one frame between pages (0x02030F02
		// 25 -> 0 -> 20 entering the Djinn page), and the snapshot taken
		// again then was of the page, whose graphics overwrite the map's
		// (the top screen frozen on garbage).
		static int menuOffFrames;
		if (menu) {
			menuOffFrames = 0;
		} else if (++menuOffFrames > 10) {
			gsMenuSnapTaken = false;
		}
		const struct GsDisplaySlot* last = &gsDisplay[gsFramesRendered & 1];
		if (mode != 1 && gsUiFieldStyle >= 2 && menu && last->frame && last->uiSplitFrame && !gsMenuSnapTaken) {
			gsMenuSnapTaken = true;
			if (!gsMenuSnap) {
				gsMenuSnap = linearMemAlign(GBA_OUTPUT_STRIDE * GBA_VIDEO_VERTICAL_PIXELS * sizeof(mColor), 0x80);
				gsMenuSpriteSnap = linearMemAlign(256 * 160 * sizeof(uint16_t), 0x80);
			}
			if (gsMenuSnap && gsMenuSpriteSnap) {
				memcpy(gsMenuSnap, last->frame, GBA_OUTPUT_STRIDE * GBA_VIDEO_VERTICAL_PIXELS * sizeof(mColor));
				memcpy(gsMenuSpriteSnap, last->spriteRows, 256 * 160 * sizeof(uint16_t));
				int yy;
				gsMenuSnapSprite = false;
				for (yy = 0; yy < 160 && !gsMenuSnapSprite; ++yy) {
					gsMenuSnapSprite = last->spriteRowUsed[yy];
				}
				gsMenuSnapScene = _sceneSprites(gba);
			}
		}
		gsMenuSnapLive = gsFrameReq.split && menu && gsMenuSnapTaken && gsMenuSnap && gsMenuSpriteSnap;
	}
	if (gsDialogHideStyle | gsDialogBlendStyle) {
		// Not over menus (0x02030172 is 1 while the field menu or one of its
		// screens is up) nor in battle (mode 1): those windows stay as is.
		struct GBA* gba = runner->core->board;
		const uint8_t* ew = (const uint8_t*) gba->memory.wram;
		// Nor before the game proper (map ID under 2): La Edad Perdida's name
		// entry isn't flagged as a menu, and its keyboard is a window.
		bool inGame = (ew[gsUiGame.mapId] | (ew[gsUiGame.mapId + 1] << 8)) >= 2;
		bool skip = ew[gsUiGame.menu] || (gba->memory.io[0] & 7) == 1 || !inGame;
		gsFrameReq.dialogHide = skip ? 0 : gsDialogHideStyle;
		gsFrameReq.dialogBlend = skip ? 0 : gsDialogBlendStyle;
	}
}

static void _drawSpriteLayer(struct mCore* core, int eyeOffset, bool faded) {
	bool isWide = screenMode >= SM_PA_TOP && gfxIsWide();
	unsigned screen_w = isWide ? 800 : 400;
	unsigned screen_h = 240;
	int wide = isWide ? 2 : 1;

	unsigned corew, coreh;
	core->currentVideoSize(core, &corew, &coreh);

	// Must match _drawTex's own sizing exactly for whichever top screen mode
	// is active, since that's where the base (terrain) frame actually lands.
	int w, h;
	if (screenMode == SM_PA_TOP) {
		w = corew * wide;
		h = coreh;
	} else {
		// Mirrors _drawTex's AF/SF path (step 2): the base frame is shown via
		// an aspect-fit or stretch-fill blit instead of a direct 1:1 draw.
		int innerw = corew * wide;
		int innerh = coreh;
		int aspectw = corew;
		int aspecth = coreh;
		int gcd = reduceFraction(&aspecth, &aspectw);
		if (screenMode == SM_AF_TOP) {
			float afw = screen_w / (float) aspectw;
			float afh = screen_h / (float) aspecth;
			if (afw * aspecth > screen_h) {
				w = innerw * afh / gcd;
				h = innerh * afh / gcd;
			} else {
				h = innerh * afw / gcd;
				w = innerw * afw / gcd;
			}
		} else { // SM_SF_TOP
			w = screen_w;
			h = screen_h;
		}
	}
	int x = (screen_w - w) / 2;
	int y = (screen_h - h) / 2;

	// w,h,x,y describe where the FULL corew x coreh base frame lands on
	// screen. Our sprite texture only holds the true 240-wide GBA content (no
	// wideView margin), so scale its on-screen size down proportionally.
	int destW = (int) ((int64_t) w * GBA_VIDEO_HORIZONTAL_PIXELS / (int) corew);
	int destH = h;
	int destX = x + eyeOffset;
	int destY = y;

	C3D_FrameDrawOn(gsCurrentEyeTarget ? gsCurrentEyeTarget : topScreen);
	ctrSetViewportSize(screen_w, screen_h, true);
	_eyeScissor();
	// Darkened like the frame under mGBA's menus (it was drawn at full
	// brightness there: the title logo showed white).
	u32 color = _setupTexFor(&spriteTexture, faded);
	ctrAddRectEx(color, destX, destY, destW, destH, 0, 0, GBA_VIDEO_HORIZONTAL_PIXELS, GBA_VIDEO_VERTICAL_PIXELS, 0);
	ctrFlushBatch();
}

// ATTEMPTED (reverted): resolution reduction for stereo-3D rendering via
// render-to-upscaleBuffer-then-sample-as-texture, in the same frame. First
// real test (Azahar, 3D on) showed half the screen rendering black --
// almost certainly a PICA200 texture-cache coherency issue (the GPU's
// separate render-target and texture caches not synchronizing within one
// frame without an explicit step this attempt didn't include). This is a
// FOURTH data point for the same lesson already written above the per-eye
// draws below: render-to-texture tricks in this exact spot have now failed
// three different ways on top of the two documented real-hardware crashes
// (VRAM-copy corruption, VRAM-fit-but-crash-at-boot, and now this same-frame
// texture-cache bug) -- not worth another attempt without a much deeper
// citro3d-specific investigation into proper cross-frame-command
// synchronization, which is out of scope here. Reverted; the direct-draw
// _drawTex path below is unchanged and known-good.

static void _drawFrame(struct mGUIRunner* runner, bool faded) {
	UNUSED(runner);
	C3D_Tex* tex = &outputTexture[activeOutputTexture];

	// SM_PA_TOP, SM_AF_TOP, SM_SF_TOP all share enum values >= SM_PA_TOP.
	// Also skip all the stereo work when the physical 3D slider is all the
	// way down: previously we always rendered both eyes regardless of the
	// slider, paying the full stereo cost even with 3D visually off.
	// Use a small deadzone instead of a strict >0 check: the slider rarely
	// reports an exact 0.0f at its physical minimum.
	bool stereoActive = screenMode >= SM_PA_TOP && gsStereoEnabled && osGet3DSliderState() > 0.01f;
#if defined(GS_DIAGNOSTICS) || defined(GS_PERF_LOG)
	gsLastSlider3D = stereoActive ? osGet3DSliderState() : 0.0f;
#endif
	// With threaded video the render thread runs a frame behind: the latest
	// finished frame goes up, and only the one before the frame just run
	// is waited for (that one is still being drawn).
	extern volatile uint32_t gsFramesEmitted;
	extern void gsVideoWaitRendered(uint32_t target);
	gsVideoWaitRendered(gsFramesEmitted - 1);
	const struct GsDisplaySlot* shown = &gsDisplay[gsFramesRendered & 1];
	// The sprite layer belongs on screen exactly when the frame shown had its
	// sprites split out (the renderer notes it per frame): right after turning
	// 3D on the base frame still holds them (and the sprite layer is stale
	// from the last time 3D was on -- drawing it showed old sprites "stuck"
	// for a moment), and right after turning it off they're missing from the
	// base and must be drawn once more, flat.
	bool spritesSplit = shown->frame ? shown->strip : gsStripBaseSprites;
	gsStripBaseSprites = stereoActive;
	gsFrameReq.strip = stereoActive;

	// Kick off the main frame transfer asynchronously (no wait yet) so the GSP
	// can be moving it to VRAM while the CPU does the work below in parallel,
	// instead of fully stalling on it right away.
	// While a menu page is up the picture taken when the menu opened goes up
	// instead, sprite layer included. Decided here, on the frame just run:
	// its windows cover over half the screen (the main bar ~25%, pages
	// 100%), or the game already hid scene sprites for a page (a frame or
	// two before its windows are in). Hiding them for a page takes the
	// people away, under half of the snapshot's count; animated scene
	// sprites (Altin mine's water splashes) come and go by one or two, and
	// counting those alternated the snapshot and the live frame (the top
	// screen shook when they differed).
	gsTopFrozen = false;
	if (gsMenuSnapLive) {
		struct GBA* gba = runner->core->board;
		gsTopFrozen = _bg0Covered(gba, 0, 20, 300) > 300 || _sceneSprites(gba) * 2 < gsMenuSnapScene;
	}
	bool frozen = gsTopFrozen;
	gsTopFrozenNow = frozen;
	mColor* frame = frozen ? gsMenuSnap : shown->frame ? shown->frame : outputBuffer;
	uint16_t* spriteRows = frozen ? gsMenuSpriteSnap : shown->frame ? shown->spriteRows : spriteTexBuffer;
	const bool* spriteRowUsed = shown->frame ? shown->spriteRowUsed : gsSpriteRowUsed;
	bool titleLifted = false;
	if (gsUiGame.on && !frozen && _gsTitleScreen(runner->core->board) && _gsTitleCopy(&frame, &spriteRows)) {
		// Both titles: our "3D" over the TM (3D on or off), before the logo
		// lift so its letters float too.
		if (gsTitleSpansNow == gsTitleSpans) {
			_gsTitleMark(frame, spriteRows, spritesSplit, 209, 114);
		} else {
			_gsTitleMark(frame, spriteRows, spritesSplit, 214, gsUiEnglish ? 36 : 41);
		}
		if (spritesSplit) {
			titleLifted = _gsTitleLift(frame, spriteRows);
		}
	} else if (gsUiGame.on && !frozen && _gsStartMenu(runner->core->board)) {
		// The start menu's smaller logo: "3D" over its TM too (in the frame,
		// at the logo's depth), on a copy only when its TM is found.
		mColor* copy = frame;
		uint16_t* copySprites = spriteRows;
		if (_gsTitleCopy(&copy, &copySprites) && gsMarkLogo((uint16_t*) copy, GBA_OUTPUT_STRIDE, false)) {
			frame = copy;
			spriteRows = copySprites;
		}
	}
	_gsFlushForDevice(frame, GBA_OUTPUT_STRIDE * GBA_VIDEO_VERTICAL_PIXELS * 2);
	GX_DisplayTransfer(
			(u32*) frame, GX_BUFFER_DIM(GBA_OUTPUT_STRIDE, GBA_VIDEO_VERTICAL_PIXELS),
			tex->data, GX_BUFFER_DIM(GBA_OUTPUT_STRIDE, 256),
			GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGB565) |
				GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB565) |
				GX_TRANSFER_OUT_TILED(1) | GX_TRANSFER_FLIP_VERT(1));

	if (hasSound == NO_SOUND) {
		mAudioBufferClear(runner->core->getAudioBuffer(runner->core));
	}

	// The renderer already wrote the sprite layer in the texture's upload
	// format (gsSpriteTexRows = spriteTexBuffer), so all that's left is
	// whether there's anything to float. (This used to be a 38400-pixel
	// conversion pass on a low-priority core-2 thread; waiting for it was
	// ~2.5 ms of the ~3 ms stereo cost on New3DS.)
	bool anySprite = false;
#ifdef GS_DIAGNOSTICS
	gsSpriteConvMs = 0;
	gsStereoMs = 0;
	u64 _stT0 = 0;
#endif
	if (spritesSplit) {
#ifdef GS_DIAGNOSTICS
		_stT0 = svcGetSystemTick();
#endif
		int yy;
		for (yy = 0; yy < 160 && !anySprite; ++yy) {
			anySprite = spriteRowUsed[yy];
		}
		if (frozen) {
			anySprite = gsMenuSnapSprite;
		}
		anySprite |= titleLifted;
	}

#ifdef GS_PERF_LOG
	// With sdmc:/3ds/mgba/stereodump.on: every 120th frame, up to 60, the base
	// frame (RGB565, GBA_OUTPUT_STRIDE wide), the sprite
	// layer (RGBA5551, 256 wide), OAM, I/O 0x60 and palette to
	// stereo_<n>.bin, to see what goes where.
	{
		// Checked once: looking a missing file up in the big diagnostics
		// folder took ~38ms on the console, a slow frame every 2s.
		static int dumpFrames, dumps;
		static bool dumpOn, dumpChecked;
		if (!dumpChecked) {
			dumpChecked = true;
			FILE* on = fopen("sdmc:/3ds/mgba/stereodump.on", "r");
			dumpOn = on != NULL;
			if (on) {
				fclose(on);
			}
		}
		if (dumpOn && dumps < 60 && ++dumpFrames >= 120) {
			dumpFrames = 0;
			char name[64];
			snprintf(name, sizeof(name), "sdmc:/3ds/mgba/stereo_%02d.bin", dumps++);
			FILE* f = fopen(name, "wb");
			if (f) {
				struct GBA* gba = runner->core->board;
				uint32_t stride = GBA_OUTPUT_STRIDE;
				fwrite(&stride, 4, 1, f);
				fwrite(frame, sizeof(mColor), GBA_OUTPUT_STRIDE * GBA_VIDEO_VERTICAL_PIXELS, f);
				fwrite(spriteRows, 2, 256 * 160, f);
				fwrite(gba->video.oam.raw, 1, 0x400, f);
				fwrite(gba->memory.io, 1, 0x60, f);
				fwrite(gba->video.palette, 1, 0x400, f);
				fclose(f);
			}
		}
	}
	// With sdmc:/3ds/mgba/encwatch.on: every 30th frame, up to 400, the frame
	// number, DISPCNT, EWRAM and IWRAM appended to encwatch.bin, to find the
	// random encounter counter (it moves with the player's steps and resets
	// when a battle starts, DISPCNT mode 1).
	{
		static bool encChecked, encOn;
		static FILE* encFile;
		static int encFrames, encDumps;
		static uint32_t encFrame;
		if (!encChecked) {
			encChecked = true;
			FILE* on = fopen("sdmc:/3ds/mgba/encwatch.on", "r");
			encOn = on != NULL;
			if (on) {
				fclose(on);
				encFile = fopen("sdmc:/3ds/mgba/encwatch.bin", "wb");
			}
		}
		++encFrame;
		if (encOn && encFile && encDumps < 400 && ++encFrames >= 30) {
			encFrames = 0;
			++encDumps;
			struct GBA* gba = runner->core->board;
			uint32_t head[2] = { encFrame, gba->memory.io[0] };
			fwrite(head, 4, 2, encFile);
			fwrite(gba->memory.wram, 1, GBA_SIZE_EWRAM, encFile);
			fwrite(gba->memory.iwram, 1, GBA_SIZE_IWRAM, encFile);
			fflush(encFile);
			if (encDumps == 400) {
				fclose(encFile);
				encFile = NULL;
			}
		}
	}
#endif

	// Now wait for the main frame transfer kicked off above to finish, since
	// the draws below need it.
	gspWaitForPPF();

#if defined(GS_DIAGNOSTICS) || defined(GS_PERF_LOG)
	gsStereoConvWaitMs = 0;
	gsStereoUploadMs = 0;
	gsStereoEyesMs = 0;
	u64 _gsT = svcGetSystemTick();
#endif
	if (spritesSplit) {
		// Skip the texture upload and the extra per-eye draws entirely when
		// there's nothing to float (menus, cutscenes with no OBJs, etc).
		if (anySprite) {
		_gsFlushForDevice(spriteRows, 256 * 160 * 2);
		C3D_SyncDisplayTransfer(
				(u32*) spriteRows, GX_BUFFER_DIM(256, 160),
				spriteTexture.data, GX_BUFFER_DIM(256, 256),
				GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGB5A1) |
					GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB5A1) |
					GX_TRANSFER_OUT_TILED(1) | GX_TRANSFER_FLIP_VERT(1));
		}
#if defined(GS_DIAGNOSTICS) || defined(GS_PERF_LOG)
		gsStereoUploadMs = (float) ((svcGetSystemTick() - _gsT) / CPU_TICKS_PER_MSEC);
		_gsT = svcGetSystemTick();
#endif
	}

	if (stereoActive) {
		// Pop-out effect: left eye sees the sprite shifted right, right eye sees
		// it shifted left (crossed disparity), so the viewer's eyes converge in
		// front of the screen plane and the sprite appears to float above the terrain.
		//
		// NOTE: three attempts at skipping the redundant second background
		// draw (it's pixel-identical for both eyes) all failed and were
		// reverted -- a raw GX_TextureCopy VRAM-to-VRAM copy (corrupted the
		// right eye twice, with no local docs for that API), and a render-
		// to-texture-then-blit version that measured real free VRAM on
		// Azahar and fit comfortably, but still crashed outright on real
		// hardware at boot. Azahar's VRAM accounting evidently doesn't match
		// the real console closely enough to trust for this. Back to the
		// simple, known-correct two-draw version; see STATUS.md before
		// trying this again.
		// Physical 3D slider scales the pop-out depth: whole pixels only, since a
		// fractional offset would just blur the sprites through texture filtering.
		// Sunk in, the picture moves the other way.
		const float reach = osGet3DSliderState() * GS_STEREO_MAX_OFFSET / 10;
		int sunk = (int) (reach * gsDepthIn + 0.5f);
		int eyeOffset = (int) (reach * (gsDepthOut + gsDepthIn) + 0.5f);
		if (!eyeOffset && gsDepthOut > -gsDepthIn) {
			eyeOffset = 1; // never flat when they're apart
		}
		eyeOffset -= sunk;
		// Filling the screen, each eye would miss a strip at its own side.
		gsEyeMargin = screenMode == SM_SF_TOP ? sunk : 0;
		gsBaseOffset = -sunk;
		gsCurrentEyeTarget = topScreen;
		_drawTex(runner->core, faded, interframeBlending);
		if (anySprite) {
			_drawSpriteLayer(runner->core, eyeOffset, faded);
		}
		gsBaseOffset = sunk;
		gsCurrentEyeTarget = topScreenRight;
#ifndef GS_NO_UPSCALE_REUSE
		gsReuseUpscale = true;
#endif
		_drawTex(runner->core, faded, interframeBlending);
		gsReuseUpscale = false;
		if (anySprite) {
			_drawSpriteLayer(runner->core, -eyeOffset, faded);
		}
		gsBaseOffset = 0;
		gsEyeMargin = 0;
		gsCurrentEyeTarget = NULL;
#ifdef GS_DIAGNOSTICS
		gsStereoMs = (float) ((svcGetSystemTick() - _stT0) / CPU_TICKS_PER_MSEC);
#endif
#if defined(GS_DIAGNOSTICS) || defined(GS_PERF_LOG)
		gsStereoEyesMs = (float) ((svcGetSystemTick() - _gsT) / CPU_TICKS_PER_MSEC);
#endif
	} else {
		_drawTex(runner->core, faded, interframeBlending);
		// 3D was just turned off: this frame's sprites are still split out of
		// the base, so put them back flat for this one frame.
		if (spritesSplit && anySprite) {
			_drawSpriteLayer(runner->core, 0, faded);
		}
		// Keep the right eye showing the same (flat) picture while 3D is off:
		// otherwise it's left cleared to black, and the frame the slider goes
		// up the screen flashes black on that side before the first stereo
		// frame arrives. It's only the final blit (the upscale pass is reused)
		// and the right buffer is transferred every frame anyway.
		if (screenMode >= SM_PA_TOP && gsStereoEnabled) {
			gsCurrentEyeTarget = topScreenRight;
#ifndef GS_NO_UPSCALE_REUSE
			gsReuseUpscale = true;
#endif
			_drawTex(runner->core, faded, interframeBlending);
			gsReuseUpscale = false;
			if (spritesSplit && anySprite) {
				_drawSpriteLayer(runner->core, 0, faded);
			}
			gsCurrentEyeTarget = NULL;
		}
#if defined(GS_DIAGNOSTICS) || defined(GS_PERF_LOG)
		gsStereoEyesMs = (float) ((svcGetSystemTick() - _gsT) / CPU_TICKS_PER_MSEC);
#endif
	}

	// The bottom screen is free while the game is on the top one (but not
	// behind mGBA's own menus: `faded` frames are their backdrop).
	if (screenMode >= SM_PA_TOP && gsMinimapEnabled && !faded) {
		gsMinimapDraw(runner->core, bottomScreen);
	}
	// Golden Sun's windows moved off the top screen (gsUiSplit), over the map.
	if (screenMode >= SM_PA_TOP && !faded) {
		gsUiDraw(bottomScreen);
	}
	// GS1's title menu: the button that shows Send (see gsXferButton).
	if (gsXferButton && gsXferRole == GS_XFER_SEND && !faded) {
		C3D_FrameDrawOn(bottomScreen);
		ctrSetViewportSize(320, 240, true);
		static const char* const lines2[2][2] = {
			{ "Toca aqui para transferir", "a Golden Sun 2 (Enviar)" },
			{ "Touch here to transfer", "to Golden Sun 2 (Send)" },
		};
		const char* const* lines = lines2[gsUiEnglish];
		int i;
		for (i = 0; i < 2; ++i) {
			int y = GS_XFER_BUTTON_Y + 22 + i * 24;
			GUIFontPrint(runner->params.font, 161, y + 1, GUI_ALIGN_HCENTER, 0xFF000000, lines[i]);
			GUIFontPrint(runner->params.font, 160, y, GUI_ALIGN_HCENTER, 0xFFFFFFFF, lines[i]);
		}
		ctrFlushBatch();
	}
	if (gsTeamShown && !faded) {
		C3D_FrameDrawOn(bottomScreen);
		ctrSetViewportSize(320, 240, true);
		gsFontPrintOutlined(runner->params.font, 314, GS_TEAM_Y + 20, 0xFF000000, 0xFFFFFFFF, gsUiEnglish ? "Team..." : "Equipo...");
		ctrFlushBatch();
	}
	if (gsFoeShown && !faded) {
		C3D_FrameDrawOn(bottomScreen);
		ctrSetViewportSize(320, 240, true);
		char line[64];
		snprintf(line, sizeof(line), gsUiEnglish ? "< Enemies: %s >" : "< Enemigos: %s >",
		         _gsShown(gsFoeLists[gsFoeGame].foes[gsFoeChoice].name));
		gsFontPrintOutlined(runner->params.font, 314, gsFoeY + 20, 0xFF000000, gsFoeChoice ? 0xFF5050FF : 0xFFFFFFFF, line);
		ctrFlushBatch();
	}
	if (gsBdShown && !faded) {
		C3D_FrameDrawOn(bottomScreen);
		ctrSetViewportSize(320, 240, true);
		char line[64];
		snprintf(line, sizeof(line), gsUiEnglish ? "< Backdrop: %s >" : "< Escenario: %s >",
		         _gsShown(gsBackdrops[gsBdGame].list[gsBdChoice[gsBdGame]].name));
		gsFontPrintOutlined(runner->params.font, 314, gsBdY + 20, 0xFF000000, gsBdChoice[gsBdGame] ? 0xFF50FF50 : 0xFFFFFFFF, line);
		ctrFlushBatch();
	}
	if (gsBgmShown >= 0 && gsFrameReq.layout != 3 && !faded) {
		C3D_FrameDrawOn(bottomScreen);
		ctrSetViewportSize(320, 240, true);
		int choice = gsBgmChoice[gsBgmShown];
		char line[64];
		snprintf(line, sizeof(line), gsUiEnglish ? "< Music: %s >" : "< M\372sica: %s >", _gsShown(gsBgmLists[gsBgmShown].songs[choice].name));
		gsFontPrintOutlined(runner->params.font, 314, gsBgmLists[gsBgmShown].y + 20, 0xFF000000, choice ? 0xFF30D0FF : 0xFFFFFFFF, line);
		ctrFlushBatch();
	}
	// The random battles switch (gsEncButton): green ON, yellow 50%, orange
	// 25%, red OFF, outlined so it reads over the minimap.
	if (gsEncButton && !faded) {
		C3D_FrameDrawOn(bottomScreen);
		ctrSetViewportSize(320, 240, true);
		static const char* const labels[2][4] = {
			{ "Batallas: ON", "Batallas: OFF", "Batallas: 50%", "Batallas: 25%" },
			{ "Battles: ON", "Battles: OFF", "Battles: 50%", "Battles: 25%" },
		};
		static const u32 colors[4] = { 0xFF50FF50, 0xFF5050FF, 0xFF40E0FF, 0xFF40A0FF };
		const char* label = labels[gsUiEnglish][gsEncMode & 3];
		int x = GS_ENC_BTN_X + GS_ENC_BTN_W - 6, y = GS_ENC_BTN_Y + 22;
		gsFontPrintOutlined(runner->params.font, x, y, 0xFF000000, colors[gsEncMode & 3], label);
		ctrFlushBatch();
	}
	if (gsRewShown && !faded) {
		C3D_FrameDrawOn(bottomScreen);
		ctrSetViewportSize(320, 240, true);
		// The rewards label: white at x1, gold when multiplied.
		static const char* const rewLabels[2][5] = {
			{ "Recompensas: x1", "Recompensas: x1.5", "Recompensas: x2", "Recompensas: x3", "Recompensas: x4" },
			{ "Rewards: x1", "Rewards: x1.5", "Rewards: x2", "Rewards: x3", "Rewards: x4" },
		};
		gsFontPrintOutlined(runner->params.font, GS_ENC_BTN_X + GS_ENC_BTN_W - 6, gsRewY + 22, 0xFF000000, gsRewardMode ? 0xFF30D0FF : 0xFFFFFFFF, rewLabels[gsUiEnglish][gsRewardMode]);
		ctrFlushBatch();
	}
	if (gsTeamOpen && !faded) {
		_gsTeamDraw(runner);
	}
}

static void _drawScreenshot(struct mGUIRunner* runner, const mColor* pixels, unsigned width, unsigned height, bool faded) {
	C3D_Tex* tex = &outputTexture[activeOutputTexture];

	if (!screenshotBuffer) {
		screenshotBuffer = linearMemAlign(256 * 224 * sizeof(mColor), 0x80);
	}
	unsigned y;
	for (y = 0; y < height; ++y) {
		memcpy(&screenshotBuffer[y * 256], &pixels[y * width], width * sizeof(mColor));
		memset(&screenshotBuffer[y * 256 + width], 0, (256 - width) * sizeof(mColor));
	}

	GSPGPU_FlushDataCache(screenshotBuffer, 256 * height * sizeof(mColor));
	C3D_SyncDisplayTransfer(
			(u32*) screenshotBuffer, GX_BUFFER_DIM(256, height),
			tex->data, GX_BUFFER_DIM(256, 256),
			GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGB565) |
				GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB565) |
				GX_TRANSFER_OUT_TILED(1) | GX_TRANSFER_FLIP_VERT(1));

	_drawTex(runner->core, faded, false);
}

#if defined(MGBA_PGO_GENERATE) || defined(GS_PERF_LOG)
#define GS_AUTOPLAY
// PGO training (stage 1 builds): sdmc:/3ds/mgba/pgo_play.txt holds
// "<mode> <slot> <frames> <rom path>". The game boots straight into that
// state and plays itself for that many frames, then the profile is written
// (added to pgo/'s) and pgo_done.txt says so: no keys, no menus, and no scene
// lost for being shorter than a flush. Modes: w walks around without
// random battles, m the same on a map, x a map with them and A in
// battle, b presses A everywhere (battles, texts, menus). In measurement
// builds, k: random battles on, the buttons from keys_<slot>.txt and the
// check's logs as if the state had been loaded from the menu (training
// builds read that file themselves, for its first 256 changes).
static char gsPgoMode = 0;
static int gsPgoSlot, gsPgoFrames, gsPgoAt, gsPgoBattle;

static bool _gsPgoRead(char* path, size_t len) {
	FILE* f = fopen("sdmc:/3ds/mgba/pgo_play.txt", "r");
	if (!f) {
		return false;
	}
	char line[PATH_MAX + 64];
	int at = 0;
	bool ok = fgets(line, sizeof(line), f) && sscanf(line, "%c %d %d %n", &gsPgoMode, &gsPgoSlot, &gsPgoFrames, &at) == 3 && at;
	fclose(f);
	if (!ok) {
		gsPgoMode = 0;
		return false;
	}
	line[strcspn(line, "\r\n")] = '\0';
	strlcpy(path, line + at, len);
	return true;
}

#ifdef MGBA_PGO_GENERATE
static uint16_t _gsPgoScript(void) {
	static struct { int frame; unsigned keys; } script[256];
	static int n = -1, at = 0;
	if (n < 0) {
		n = 0;
		char path[64];
		snprintf(path, sizeof(path), "sdmc:/3ds/mgba/keys_%d.txt", gsPgoSlot);
		FILE* f = fopen(path, "r");
		while (f && n < 256 && fscanf(f, "%d %x", &script[n].frame, &script[n].keys) == 2) {
			++n;
		}
		if (f) {
			fclose(f);
		}
	}
	while (at + 1 < n && script[at + 1].frame <= gsPgoAt) {
		++at;
	}
	return n ? script[at].keys : 0;
}
#endif

static uint16_t _gsPgoKeys(const struct GBA* gba) {
	static const uint16_t dirs[] = { 0x10, 0x80, 0x20, 0x40 }; // right, down, left, up
	uint16_t keys = 0;
	if (gsPgoMode != 'b' && gsPgoMode != 'k') {
		// Running: long legs in towns, short ones on a map (m, x), so the
		// walk doesn't enter the town next to it.
		keys = dirs[(gsPgoAt / (gsPgoMode == 'w' ? 100 : 32)) & 3] | 2;
	}
	// In battle (BG mode 1, as video.c's harness tells it) only A counts; on a
	// map it would open the menu and stay there.
	bool battle = gba && (gba->memory.io[0] & 7) == 1;
	gsPgoBattle += battle;
#ifdef MGBA_PGO_GENERATE
	if (gsPgoMode == 'k') {
		return _gsPgoScript();
	}
#endif
	if (gsPgoMode == 'b' || (gsPgoMode == 'x' && battle)) {
		keys = gsPgoAt % 40 >= 32;
	}
	return keys;
}

static int gsPgoSongBack = 0;
// Each frame's end (gui-runner.c).
void gsPgoFrame(struct mGUIRunner* runner) {
	if (!gsPgoMode) {
		return;
	}
	if (gsPgoAt == 0) {
		mCoreLoadState(runner->core, gsPgoSlot, SAVESTATE_RTC);
#ifdef MGBA_PGO_GENERATE
		extern void __gcov_reset(void);
		__gcov_reset(); // booting isn't what to optimize for
#else
		extern void gsDeterminismStart(int slot);
		gsDeterminismStart(gsPgoSlot);
		FILE* song = fopen("sdmc:/3ds/mgba/pgo_song.txt", "r");
		if (song) {
			int battle = 0, map = 0;
			int foe = 0;
			// (A fourth one: the enemies chosen in the battle, at frame 300.)
			fscanf(song, "%d %d %d %d", &battle, &map, &foe, &gsFoeLater);
			int backdrop = 0;
			if (fscanf(song, "%d", &backdrop) != 1 || backdrop < 0) {
				backdrop = 0;
			}
			// (And a sixth: the frame the game's own song comes back at.)
			fscanf(song, "%d", &gsPgoSongBack);
			gsBdChoice[0] = backdrop < gsBackdrops[0].count ? backdrop : 0;
			gsBdChoice[1] = backdrop < gsBackdrops[1].count ? backdrop : 0;
			gsFoeGame = _gsListsOf(runner->core->board) != 0;
			gsFoeChoice = foe > 0 && foe < GS_FOES ? foe : 0;
			int l;
			for (l = 0; l < 4; ++l) {
				int n = l & 1 ? map : battle;
				gsBgmChoice[l] = n > 0 && n < gsBgmLists[l].count ? n : 0;
			}
			fclose(song);
		}
#endif
	}
	gsEncMode = gsPgoMode == 'x' || gsPgoMode == 'k' ? 0 : 1;
	if (gsPgoSongBack && gsPgoAt == gsPgoSongBack) {
		memset(gsBgmChoice, 0, sizeof(gsBgmChoice));
	}
	if (++gsPgoAt <= gsPgoFrames) {
		return;
	}
#ifdef MGBA_PGO_GENERATE
	__gcov_dump();
#endif
	FILE* f = fopen("sdmc:/3ds/mgba/pgo_done.txt", "w");
	if (f) {
		fprintf(f, "frames=%d battle=%d\n", gsPgoAt - 1, gsPgoBattle);
		fclose(f);
	}
	while (true) {
		svcSleepThread(100000000LL); // the script closes the emulator
	}
}
#endif

#if defined(GS_PERF_LOG) || defined(GS_DIAGNOSTICS)
// (video.c: the check's scripted buttons leave the walk alone.)
bool gsFoeWalking(void) {
	return gsFoeWalk;
}
#endif

static uint16_t _pollGameInput(struct mGUIRunner* runner) {
	UNUSED(runner);
	if (gsFoeWalk) {
		return gsFoeWalk / 40 & 1 ? 0x20 : 0x10; // left, right
	}
#ifdef GS_AUTOPLAY
	if (gsPgoMode) {
		return _gsPgoKeys(runner->core->platform(runner->core) == mPLATFORM_GBA ? runner->core->board : NULL);
	}
#endif

	hidScanInput();
	uint32_t activeKeys = hidKeysHeld();
	uint16_t keys = mInputMapKeyBits(&runner->core->inputMap, _3DS_INPUT, activeKeys, 0);
	keys |= (activeKeys >> 24) & 0xF0;
	return keys;
}

static void _incrementScreenMode(struct mGUIRunner* runner) {
	UNUSED(runner);
	screenMode = (screenMode + 1) % SM_MAX;
	mCoreConfigSetUIntValue(&runner->config, "screenMode", screenMode);
}

static void _setFrameLimiter(struct mGUIRunner* runner, bool limit) {
	UNUSED(runner);
	if (frameLimiter == limit) {
		return;
	}
	frameLimiter = limit;
}

static bool _running(struct mGUIRunner* runner) {
	UNUSED(runner);
#ifdef GS_EXIT_TRACE
	bool on = aptMainLoop();
	if (!on) {
		GS_XT("aptMainLoop false");
	}
	return on;
#else
	return aptMainLoop();
#endif
}

static uint32_t _pollInput(const struct mInputMap* map) {
	hidScanInput();
	int activeKeys = hidKeysHeld();
	return mInputMapKeyBits(map, _3DS_INPUT, activeKeys, 0);
}

static enum GUICursorState _pollCursor(unsigned* x, unsigned* y) {
	hidScanInput();
	if (!(hidKeysHeld() & KEY_TOUCH)) {
		return GUI_CURSOR_NOT_PRESENT;
	}
	touchPosition pos;
	hidTouchRead(&pos);
	*x = pos.px;
	*y = pos.py;
	return GUI_CURSOR_DOWN;
}

static void _sampleRotation(struct mRotationSource* source) {
	struct m3DSRotationSource* rotation = (struct m3DSRotationSource*) source;
	// Work around ctrulib getting the entries wrong
	rotation->accel = *(accelVector*) &hidSharedMem[0x48];
	rotation->gyro = *(angularRate*) &hidSharedMem[0x5C];
}

static int32_t _readTiltX(struct mRotationSource* source) {
	struct m3DSRotationSource* rotation = (struct m3DSRotationSource*) source;
	return rotation->accel.x << 18L;
}

static int32_t _readTiltY(struct mRotationSource* source) {
	struct m3DSRotationSource* rotation = (struct m3DSRotationSource*) source;
	return rotation->accel.y << 18L;
}

static int32_t _readGyroZ(struct mRotationSource* source) {
	struct m3DSRotationSource* rotation = (struct m3DSRotationSource*) source;
	return rotation->gyro.y << 17L; // Yes, y
}

static void _startRequestImage(struct mImageSource* source, unsigned w, unsigned h, int colorFormats) {
	UNUSED(colorFormats);
	struct m3DSImageSource* imageSource = (struct m3DSImageSource*) source;

	if (!camInitialized) {
		camInit();
		camInitialized = true;
	}

	_resetCamera(imageSource);

	CAMU_SetTrimming(PORT_CAM1, true);
	CAMU_SetTrimmingParamsCenter(PORT_CAM1, w, h, 176, 144);
	CAMU_GetBufferErrorInterruptEvent(&imageSource->handles[1], PORT_CAM1);

	if (imageSource->bufferSize != w * h * 2 && imageSource->buffer) {
		free(imageSource->buffer);
		imageSource->buffer = NULL;
	}
	imageSource->bufferSize = w * h * 2;
	if (!imageSource->buffer) {
		imageSource->buffer = malloc(imageSource->bufferSize);
	}
	CAMU_GetMaxBytes(&imageSource->transferSize, w, h);
	CAMU_SetTransferBytes(PORT_CAM1, imageSource->transferSize, w, h);
	CAMU_Activate(imageSource->cam);
	CAMU_ClearBuffer(PORT_CAM1);
	CAMU_StartCapture(PORT_CAM1);

	if (imageSource->cam) {
		CAMU_SetReceiving(&imageSource->handles[0], imageSource->buffer, PORT_CAM1, imageSource->bufferSize, imageSource->transferSize);
	}
}

static void _stopRequestImage(struct mImageSource* source) {
	struct m3DSImageSource* imageSource = (struct m3DSImageSource*) source;

	free(imageSource->buffer);
	imageSource->buffer = NULL;
	svcCloseHandle(imageSource->handles[0]);
	svcCloseHandle(imageSource->handles[1]);

	CAMU_StopCapture(PORT_CAM1);
	CAMU_Activate(SELECT_NONE);
}


static void _requestImage(struct mImageSource* source, const void** buffer, size_t* stride, enum mColorFormat* colorFormat) {
	struct m3DSImageSource* imageSource = (struct m3DSImageSource*) source;

	if (!imageSource->cam) {
		memset(imageSource->buffer, 0, imageSource->bufferSize);
		*buffer = imageSource->buffer;
		*stride = 128;
		*colorFormat = mCOLOR_RGB565;
		return;
	}

	s32 i;
	svcWaitSynchronizationN(&i, imageSource->handles, 2, false, U64_MAX);

	if (i == 0) {
		*buffer = imageSource->buffer;
		*stride = 128;
		*colorFormat = mCOLOR_RGB565;
	} else {
		CAMU_ClearBuffer(PORT_CAM1);
		CAMU_StartCapture(PORT_CAM1);
	}

	svcCloseHandle(imageSource->handles[0]);
	CAMU_SetReceiving(&imageSource->handles[0], imageSource->buffer, PORT_CAM1, imageSource->bufferSize, imageSource->transferSize);
}

#if defined(GS_DIAGNOSTICS) || defined(GS_PERF_LOG)
// Per-frame audio health, read and reset by gsHistoryPush (gui-runner.c).
// An underrun means the DSP had nothing left to play (audible gap); a drop
// means every buffer was still busy so this chunk of audio was thrown away.
int gsAudioUnderrunCount = 0;
int gsAudioDropCount = 0;
int gsAudioMinQueued = -1;
// Last dynamic-rate-control adjustment applied, in basis points (100 = 1%).
int gsAudioRateAdjustBp = 0;

// Times a fixed busy loop with the New3DS speedup (804MHz + L2) off and
// then on. osSetSpeedupEnable fails silently if ptm:sysm isn't available,
// so a ratio near 1 means the core never actually ran at 804MHz.
static u64 _gsTimeBusyLoop(void) {
	u32 n = 4000000;
	u64 t0 = svcGetSystemTick();
	__asm__ volatile("1: subs %0, %0, #1\n\tbne 1b" : "+r"(n) : : "cc");
	return svcGetSystemTick() - t0;
}

void gsMeasureSpeedup(float* msSlow, float* msFast) {
	bool wasOn = gsSpeedupRequested;
	_gsSetSpeedup(false);
	*msSlow = (float) (_gsTimeBusyLoop() / CPU_TICKS_PER_MSEC);
	_gsSetSpeedup(true);
	*msFast = (float) (_gsTimeBusyLoop() / CPU_TICKS_PER_MSEC);
	_gsSetSpeedup(wasOn);
}
#endif

static float gsAudioBaseRate = 0;

static void _setAudioBaseRate(unsigned sampleRate) {
	gsAudioBaseRate = sampleRate * fpsRatio;
	ndspChnSetRate(0, gsAudioBaseRate);
}

static bool _isDspBufferBusy(int id) {
	return dspBuffer[id].status == NDSP_WBUF_QUEUED || dspBuffer[id].status == NDSP_WBUF_PLAYING;
}

// Picks the next free DSP buffer (advancing bufferId) and resets it, or
// returns NULL if all of them are still queued/playing.
static ndspWaveBuf* _claimDspBuffer(void) {
	int startId = bufferId;
	while (_isDspBufferBusy(bufferId)) {
		bufferId = (bufferId + 1) & (DSP_BUFFERS - 1);
		if (bufferId == startId) {
			return NULL;
		}
	}
	ndspWaveBuf* wb = &dspBuffer[bufferId];
	void* tmpBuf = wb->data_pcm16;
	memset(wb, 0, sizeof(*wb));
	wb->data_pcm16 = tmpBuf;
	wb->nsamples = AUDIO_SAMPLES;
	return wb;
}

// Slow audio (Configure > Slow audio): what the DSP plays while the emulation
// runs below full speed and makes less than a second of audio per second
// (the Old 3DS runs Golden Sun at ~45%).
//  0 Gaps: the plain rate; when the queue runs dry, a silence cushion.
//  1 Slowed: the playback rate follows the emulation's speed (lower pitch).
//  2 Stretched: the plain rate, the audio stretched in time keeping its pitch
//    (WSOLA: overlapping grains, each spliced where it best continues the
//    previous one).
// Modes 1 and 2 only act below ~90% speed; above, they play as mode 0.
// (gsSlowAudio and gsAudioLastPost are declared at the top.)
// Emulation speed: audio made per second / the DSP's plain rate, smoothed.
static float gsAudioSpeed = 1.0f;
static bool gsSlowActive = false;

static void _gsAudioMeasureSpeed(void) {
	u64 now = svcGetSystemTick();
	if (gsAudioLastPost && gsAudioBaseRate > 0) {
		float dt = (float) (now - gsAudioLastPost) / (CPU_TICKS_PER_MSEC * 1000.0f);
		// (Longer gaps: a menu or a load, not the emulation's pace.)
		if (dt > 0 && dt < 0.25f) {
			float speed = AUDIO_SAMPLES / dt / gsAudioBaseRate;
			if (speed > 1.5f) {
				speed = 1.5f;
			}
			gsAudioSpeed += 0.05f * (speed - gsAudioSpeed);
		}
	}
	gsAudioLastPost = now;
	// Hysteresis, so a game near full speed doesn't keep switching.
	if (gsSlowActive && gsAudioSpeed > 0.97f) {
		gsSlowActive = false;
	} else if (!gsSlowActive && gsAudioSpeed < 0.9f) {
		gsSlowActive = true;
	}
}

// Time stretch (mode 2). Positions are absolute frame counts (stereo pairs).
#define GS_TS_RING 8192
#define GS_TS_GRAIN 1024
#define GS_TS_OVERLAP 256
#define GS_TS_HOP (GS_TS_GRAIN - GS_TS_OVERLAP)
#define GS_TS_SEEK 128
#define GS_TS_TARGET 2048
#define GS_TS_OUT 4096
static int16_t gsTsIn[GS_TS_RING * 2];
static uint32_t gsTsWrite;
static double gsTsPos;
static int16_t gsTsTail[GS_TS_OVERLAP * 2];
static int16_t gsTsOut[GS_TS_OUT * 2];
static uint32_t gsTsOutRead, gsTsOutWrite;
static bool gsTsPrimed = false;

static inline int16_t _gsTsIn(uint32_t frame, int ch) {
	return gsTsIn[((frame & (GS_TS_RING - 1)) << 1) | ch];
}

static void _gsTsReset(void) {
	gsTsPrimed = false;
	gsTsOutRead = gsTsOutWrite = 0;
	// (Counting from 0 again: the ring holds no audio from before.)
	gsTsWrite = 0;
}

// One grain: GS_TS_HOP frames of output, the first GS_TS_OVERLAP crossfaded
// from the last grain's continuation. False if the input isn't there yet.
static bool _gsTsGrain(void) {
	uint32_t fill = gsTsWrite - (uint32_t) gsTsPos;
	if (!gsTsPrimed || fill > GS_TS_RING - GS_TS_GRAIN - 2 * GS_TS_SEEK) {
		// Start (or far behind): from GS_TS_TARGET frames back, fading in.
		if (gsTsWrite < GS_TS_TARGET + GS_TS_GRAIN + 2 * GS_TS_SEEK) {
			return false;
		}
		gsTsPos = gsTsWrite - GS_TS_TARGET;
		memset(gsTsTail, 0, sizeof(gsTsTail));
		gsTsPrimed = true;
		fill = GS_TS_TARGET;
	}
	uint32_t want = (uint32_t) gsTsPos;
	if (want + GS_TS_SEEK + GS_TS_GRAIN > gsTsWrite) {
		return false;
	}
	// The splice that best continues the tail (mono, every 4th frame).
	int best = 0;
	float bestScore = -1e30f;
	int d;
	for (d = -GS_TS_SEEK; d <= GS_TS_SEEK; d += 4) {
		float corr = 0, energy = 1;
		int k;
		for (k = 0; k < GS_TS_OVERLAP; k += 4) {
			uint32_t f = want + d + k;
			float x = (float) (_gsTsIn(f, 0) + _gsTsIn(f, 1));
			float t = (float) (gsTsTail[k * 2] + gsTsTail[k * 2 + 1]);
			corr += x * t;
			energy += x * x;
		}
		float score = corr * (corr < 0 ? -corr : corr) / energy;
		if (score > bestScore) {
			bestScore = score;
			best = d;
		}
	}
	uint32_t start = want + best;
	int i;
	for (i = 0; i < GS_TS_HOP; ++i) {
		uint32_t o = (gsTsOutWrite + i) & (GS_TS_OUT - 1);
		int ch;
		for (ch = 0; ch < 2; ++ch) {
			int s = _gsTsIn(start + i, ch);
			if (i < GS_TS_OVERLAP) {
				int w = (i << 8) / GS_TS_OVERLAP;
				s = (gsTsTail[i * 2 + ch] * (256 - w) + s * w) >> 8;
			}
			gsTsOut[o * 2 + ch] = s;
		}
	}
	gsTsOutWrite += GS_TS_HOP;
	for (i = 0; i < GS_TS_OVERLAP; ++i) {
		gsTsTail[i * 2] = _gsTsIn(start + GS_TS_HOP + i, 0);
		gsTsTail[i * 2 + 1] = _gsTsIn(start + GS_TS_HOP + i, 1);
	}
	// Input taken at the emulation's speed, nudged to keep GS_TS_TARGET
	// frames of input in hand.
	float speed = gsAudioSpeed < 0.15f ? 0.15f : gsAudioSpeed;
	float hop = GS_TS_HOP * speed * (1.0f + 0.5f * ((float) fill - GS_TS_TARGET) / GS_TS_TARGET);
	if (hop < GS_TS_HOP * 0.1f) {
		hop = GS_TS_HOP * 0.1f;
	} else if (hop > GS_TS_HOP * 1.25f) {
		hop = GS_TS_HOP * 1.25f;
	}
	gsTsPos += hop;
	return true;
}

// Gaps (mode 0, and 1): when the emulation is slow the DSP queue runs dry
// between buffers, and the hard stop and restart of the waveform clicked.
// A buffer that will run out before the next one arrives (the queue's time
// left against the time the next buffer takes to be made) ends in a short
// fade-out, and the buffer after a gap, or after a faded end, starts with a
// fade-in. The gaps stay; only their edges are softened. (Erring toward
// fading -- twice the expected wait plus 30ms, 8ms fades -- was tried on the
// Old on 2026-11-22: it sounded worse, the dips felt like slowdown.)
#define GS_AUDIO_FADE 128
static bool gsAudioFadedOut = false;

static void _gsFadeGaps(int16_t* pcm, int queuedBefore) {
	int i;
	if (queuedBefore == 0 || gsAudioFadedOut) {
		for (i = 0; i < GS_AUDIO_FADE; ++i) {
			pcm[i * 2] = pcm[i * 2] * i / GS_AUDIO_FADE;
			pcm[i * 2 + 1] = pcm[i * 2 + 1] * i / GS_AUDIO_FADE;
		}
	}
	gsAudioFadedOut = false;
	// (Predicted only for Gaps: Slowed down plays at another rate and keeps
	// its queue from running dry.)
	if (!gsSlowActive || gsAudioBaseRate <= 0 || gsSlowAudio != 0) {
		return;
	}
	// Seconds the queue plays after this buffer is added (queuedBefore
	// counts silence just added for an underrun only through the DSP's own
	// state, so count the busy buffers again).
	int busy = 0;
	int q;
	for (q = 0; q < DSP_BUFFERS; ++q) {
		if (_isDspBufferBusy(q)) {
			++busy;
		}
	}
	float bufferTime = AUDIO_SAMPLES / gsAudioBaseRate;
	float played = busy ? ndspChnGetSamplePos(0) / gsAudioBaseRate : 0;
	float left = (busy + 1) * bufferTime - played;
	float nextIn = AUDIO_SAMPLES / (gsAudioSpeed * gsAudioBaseRate);
	if (left < nextIn) {
		for (i = 0; i < GS_AUDIO_FADE; ++i) {
			int s = AUDIO_SAMPLES - GS_AUDIO_FADE + i;
			pcm[s * 2] = pcm[s * 2] * (GS_AUDIO_FADE - 1 - i) / GS_AUDIO_FADE;
			pcm[s * 2 + 1] = pcm[s * 2 + 1] * (GS_AUDIO_FADE - 1 - i) / GS_AUDIO_FADE;
		}
		gsAudioFadedOut = true;
	}
}

static void _postAudioBuffer(struct mAVStream* stream, struct mAudioBuffer* buffer) {
	UNUSED(stream);
	if (hasSound == DSP_SUPPORTED) {
		int queued = 0;
		int q;
		for (q = 0; q < DSP_BUFFERS; ++q) {
			if (_isDspBufferBusy(q)) {
				++queued;
			}
		}
		_gsAudioMeasureSpeed();
		if (gsSlowAudio == 2 && gsSlowActive && gsAudioBaseRate > 0) {
			// Stretched: everything that comes in goes to the stretcher, and
			// grains go out while the DSP queue is below its cushion.
			static int16_t in[AUDIO_SAMPLES * 2];
			mAudioBufferRead(buffer, in, AUDIO_SAMPLES);
			int i;
			for (i = 0; i < AUDIO_SAMPLES; ++i) {
				uint32_t f = (gsTsWrite + i) & (GS_TS_RING - 1);
				gsTsIn[f * 2] = in[i * 2];
				gsTsIn[f * 2 + 1] = in[i * 2 + 1];
			}
			gsTsWrite += AUDIO_SAMPLES;
			ndspChnSetRate(0, gsAudioBaseRate);
#if defined(GS_DIAGNOSTICS) || defined(GS_PERF_LOG)
			if (gsAudioMinQueued < 0 || queued < gsAudioMinQueued) {
				gsAudioMinQueued = queued;
			}
			if (queued == 0) {
				++gsAudioUnderrunCount;
			}
			gsAudioRateAdjustBp = (int) ((gsAudioSpeed - 1.0f) * 10000.0f);
#endif
			while (queued < GS_AUDIO_CUSHION_BUFFERS) {
				while (gsTsOutWrite - gsTsOutRead < AUDIO_SAMPLES && _gsTsGrain()) {
				}
				if (gsTsOutWrite - gsTsOutRead < AUDIO_SAMPLES) {
					break;
				}
				ndspWaveBuf* wb = _claimDspBuffer();
				if (!wb) {
					break;
				}
				for (i = 0; i < AUDIO_SAMPLES; ++i) {
					uint32_t o = (gsTsOutRead + i) & (GS_TS_OUT - 1);
					wb->data_pcm16[i * 2] = gsTsOut[o * 2];
					wb->data_pcm16[i * 2 + 1] = gsTsOut[o * 2 + 1];
				}
				gsTsOutRead += AUDIO_SAMPLES;
				_gsFlushForDevice(wb->data_pcm16, AUDIO_SAMPLES * 2 * sizeof(int16_t));
				ndspChnWaveBufAdd(0, wb);
				++queued;
			}
			return;
		}
		_gsTsReset();
#if defined(GS_DIAGNOSTICS) || defined(GS_PERF_LOG)
		if (gsAudioMinQueued < 0 || queued < gsAudioMinQueued) {
			gsAudioMinQueued = queued;
		}
		if (queued == 0) {
			++gsAudioUnderrunCount;
		}
#endif
		// Emulation and DSP consumption run at the same rate, so whatever lead
		// the queue has persists -- left alone it settles at ~1 buffer (~39ms),
		// and any 2-3 slow frames then starve the DSP. When it has already run
		// dry (startup, or right after a stall -- the gap is already audible),
		// queue silence ahead of the new audio to rebuild a cushion that can
		// absorb the next short spike.
		if (gsAudioBaseRate > 0) {
			float gain = GS_AUDIO_DRC_GAIN;
			float max = GS_AUDIO_DRC_MAX;
			float base = gsAudioBaseRate;
			if (gsSlowAudio == 1 && gsSlowActive) {
				// Slowed: play at the emulation's speed, with a firmer pull
				// toward the cushion (the speed estimate lags).
				float speed = gsAudioSpeed < 0.25f ? 0.25f : gsAudioSpeed;
				base *= speed;
				gain *= 4;
				max *= 5;
			}
			float adjust = gain * (queued - GS_AUDIO_CUSHION_BUFFERS);
			if (adjust > max) {
				adjust = max;
			} else if (adjust < -max) {
				adjust = -max;
			}
			ndspChnSetRate(0, base * (1.0f + adjust));
#if defined(GS_DIAGNOSTICS) || defined(GS_PERF_LOG)
			gsAudioRateAdjustBp = (int) (adjust * 10000.0f);
#endif
		}
		if (queued == 0) {
			int k;
			for (k = 0; k < GS_AUDIO_CUSHION_BUFFERS - 1; ++k) {
				ndspWaveBuf* silence = _claimDspBuffer();
				if (!silence) {
					break;
				}
				memset(silence->data_pcm16, 0, AUDIO_SAMPLES * 2 * sizeof(int16_t));
				_gsFlushForDevice(silence->data_pcm16, AUDIO_SAMPLES * 2 * sizeof(int16_t));
				ndspChnWaveBufAdd(0, silence);
			}
		}
		ndspWaveBuf* wb = _claimDspBuffer();
		if (!wb) {
#if defined(GS_DIAGNOSTICS) || defined(GS_PERF_LOG)
			++gsAudioDropCount;
#endif
			mAudioBufferClear(buffer);
			return;
		}
		mAudioBufferRead(buffer, wb->data_pcm16, AUDIO_SAMPLES);
		_gsFadeGaps(wb->data_pcm16, queued);
		_gsFlushForDevice(wb->data_pcm16, AUDIO_SAMPLES * 2 * sizeof(int16_t));
		ndspChnWaveBufAdd(0, wb);
	}
}

static void _audioRateChanged(struct mAVStream* stream, unsigned sampleRate) {
	UNUSED(stream);
	if (!sampleRate) {
		sampleRate = 32768;
	}
	_setAudioBaseRate(sampleRate);
}

static enum GUIKeyboardStatus _keyboardRun(struct GUIKeyboardParams* keyboard) {
	SwkbdState swkbd;
	swkbdInit(&swkbd, SWKBD_TYPE_NORMAL, 2, keyboard->maxLen);
	swkbdSetInitialText(&swkbd, keyboard->result);
	if (keyboard->multiline) {
		swkbdSetFeatures(&swkbd, SWKBD_MULTILINE);
	}

	SwkbdButton button = swkbdInputText(&swkbd,  keyboard->result, sizeof( keyboard->result));
	if (button == SWKBD_BUTTON_CONFIRM) {
		return GUI_KEYBOARD_DONE;
	} else {
		return GUI_KEYBOARD_CANCEL;
	}
}

THREAD_ENTRY _core2Test(void* context) {
	UNUSED(context);
}

// The Golden Sun series as one entry of the game list: in Spanish, Normal
// is the originals (Golden Sun AGSS, La Edad Perdida AGFS), Hard the
// Reloaded hacks (AGSI over 8MB, AGFI over 16MB: the Italian originals are
// those sizes); in English, the USA/Europe originals (AGSE, AGFE). Picking it
// asks the language (when both are there), then the difficulty (Spanish,
// when both are there), then the game.
enum { GS_SERIES_N1, GS_SERIES_N2, GS_SERIES_H1, GS_SERIES_H2, GS_SERIES_E1, GS_SERIES_E2, GS_SERIES_MAX };

static int _gsSeriesKind(const char* dirPath, const char* name) {
	size_t len = strlen(name);
	if (len < 4 || strcasecmp(name + len - 4, ".gba")) {
		return -1;
	}
	char path[PATH_MAX];
	snprintf(path, sizeof(path), "%s%s%s", dirPath, (dirPath[0] && dirPath[strlen(dirPath) - 1] == '/') ? "" : "/", name);
	struct VFile* vf = VFileOpen(path, O_RDONLY);
	if (!vf) {
		return -1;
	}
	char code[4] = { 0 };
	ssize_t size = vf->size(vf);
	if (vf->seek(vf, 0xAC, SEEK_SET) != 0xAC || vf->read(vf, code, 4) != 4) {
		code[0] = 0;
	}
	vf->close(vf);
	if (!memcmp(code, "AGSS", 4)) {
		return GS_SERIES_N1;
	}
	if (!memcmp(code, "AGFS", 4)) {
		return GS_SERIES_N2;
	}
	if (!memcmp(code, "AGSI", 4) && size > 0x800000) {
		return GS_SERIES_H1;
	}
	if (!memcmp(code, "AGFI", 4) && size > 0x1000000) {
		return GS_SERIES_H2;
	}
	if (!memcmp(code, "AGSE", 4) && size == 0x800000) {
		return GS_SERIES_E1;
	}
	if (!memcmp(code, "AGFE", 4) && size == 0x1000000) {
		return GS_SERIES_E2;
	}
	return -1;
}

static bool _gsSeriesMember(const char* dirPath, const char* name) {
	return _gsSeriesKind(dirPath, name) >= 0;
}

// A menu of `n` titles; the index picked, or -1 on back/cancel.
static int _gsSeriesAsk(struct GUIParams* params, const char* title, const char** titles, int n) {
	struct GUIMenu menu = {
		.title = title,
		.index = 0,
	};
	GUIMenuItemListInit(&menu.items, 0);
	int i;
	for (i = 0; i < n; ++i) {
		*GUIMenuItemListAppend(&menu.items) = (struct GUIMenuItem) { .title = titles[i], .data = GUI_V_U(i) };
	}
	struct GUIMenuItem* item;
	int picked = -1;
	if (GUIShowMenu(params, &menu, &item) == GUI_MENU_EXIT_ACCEPT) {
		picked = item->data.v.u;
	}
	GUIMenuItemListDeinit(&menu.items);
	return picked;
}

// `lang`: -1 asks (when both languages have a game), 0 Spanish, 1 English.
static bool _gsSeriesChooseLang(struct GUIParams* params, const char* dirPath, char* outPath, size_t outLen, int lang);

static bool _gsSeriesChoose(struct GUIParams* params, const char* dirPath, char* outPath, size_t outLen) {
	return _gsSeriesChooseLang(params, dirPath, outPath, outLen, -1);
}

static bool _gsSeriesChooseLang(struct GUIParams* params, const char* dirPath, char* outPath, size_t outLen, int lang) {
	char names[GS_SERIES_MAX][PATH_MAX] = { { 0 } };
	struct VDir* dir = VDirOpen(dirPath);
	if (!dir) {
		return false;
	}
	struct VDirEntry* de;
	while ((de = dir->listNext(dir))) {
		const char* name = de->name(de);
		if (de->type(de) == VFS_DIRECTORY || name[0] == '.') {
			continue;
		}
		int kind = _gsSeriesKind(dirPath, name);
		if (kind >= 0 && !names[kind][0]) {
			strlcpy(names[kind], name, PATH_MAX);
		}
	}
	dir->close(dir);
	bool spanish = names[GS_SERIES_N1][0] || names[GS_SERIES_N2][0] || names[GS_SERIES_H1][0] || names[GS_SERIES_H2][0];
	bool english = names[GS_SERIES_E1][0] || names[GS_SERIES_E2][0];
	// A language given: only its games (backing out leaves the menus).
	if (lang == 0 && spanish) {
		english = false;
	} else if (lang == 1 && english) {
		spanish = false;
	}
	while (true) {
		// Language, when both have a game.
		bool inEnglish = english;
		if (spanish && english) {
			const char* langs[] = { "Espanol", "English" };
			int lang = _gsSeriesAsk(params, "Idioma / Language", langs, 2);
			if (lang < 0) {
				return false;
			}
			inEnglish = lang == 1;
		}
		if (inEnglish) {
			const char* games[2];
			int kinds[2];
			int n = 0;
			if (names[GS_SERIES_E1][0]) {
				games[n] = "Golden Sun";
				kinds[n++] = GS_SERIES_E1;
			}
			if (names[GS_SERIES_E2][0]) {
				games[n] = "Golden Sun: The Lost Age";
				kinds[n++] = GS_SERIES_E2;
			}
			int game = _gsSeriesAsk(params, "English", games, n);
			if (game >= 0) {
				snprintf(outPath, outLen, "%s%s%s", dirPath, (dirPath[0] && dirPath[strlen(dirPath) - 1] == '/') ? "" : "/", names[kinds[game]]);
				return true;
			}
			if (!spanish) {
				return false;
			}
			continue;
		}
		// Difficulty, when both pairs have a game.
		bool normal = names[GS_SERIES_N1][0] || names[GS_SERIES_N2][0];
		bool hard = names[GS_SERIES_H1][0] || names[GS_SERIES_H2][0];
		int first;
		if (normal && hard) {
			const char* levels[] = { "Normal (originales)", "Dificil (Reloaded)" };
			int level = _gsSeriesAsk(params, "Dificultad", levels, 2);
			if (level < 0) {
				if (english) {
					continue; // back to the language
				}
				return false;
			}
			first = level ? GS_SERIES_H1 : GS_SERIES_N1;
		} else {
			first = normal ? GS_SERIES_N1 : GS_SERIES_H1;
		}
		const char* games[2];
		int kinds[2];
		int n = 0;
		if (names[first][0]) {
			games[n] = "Golden Sun 1";
			kinds[n++] = first;
		}
		if (names[first + 1][0]) {
			games[n] = "Golden Sun 2: La Edad Perdida";
			kinds[n++] = first + 1;
		}
		int game = _gsSeriesAsk(params, first == GS_SERIES_N1 ? "Normal" : "Dificil", games, n);
		if (game >= 0) {
			snprintf(outPath, outLen, "%s%s%s", dirPath, (dirPath[0] && dirPath[strlen(dirPath) - 1] == '/') ? "" : "/", names[kinds[game]]);
			return true;
		}
		if (!(normal && hard) && !english) {
			return false;
		}
	}
}

static const struct GUIFileGroup _gsSeries = {
	.title = "Golden Sun",
	.member = _gsSeriesMember,
	.choose = _gsSeriesChoose,
};

// The CIA ("Golden Sun 3D" on the HOME menu) with nothing to boot: the first
// Golden Sun ROM in the last folder used or the usual ROM folders, as a path
// in `out`.
static bool _gsSeriesFind(const char* lastDir, char* out, size_t outLen) {
	const char* dirs[] = { lastDir, "/roms/gba", "/roms", "/gba", "/golden sun", "/_gba", "/3ds/mgba/roms", "/3ds/mgba", "/" };
	size_t i;
	for (i = 0; i < sizeof(dirs) / sizeof(*dirs); ++i) {
		const char* dirPath = dirs[i];
		if (!dirPath || !dirPath[0]) {
			continue;
		}
		struct VDir* dir = VDirOpen(dirPath);
		if (!dir) {
			continue;
		}
		struct VDirEntry* de;
		bool found = false;
		while ((de = dir->listNext(dir))) {
			const char* name = de->name(de);
			if (de->type(de) == VFS_DIRECTORY || name[0] == '.') {
				continue;
			}
			if (_gsSeriesKind(dirPath, name) >= 0) {
				snprintf(out, outLen, "%s%s%s", dirPath, dirPath[strlen(dirPath) - 1] == '/' ? "" : "/", name);
				found = true;
				break;
			}
		}
		dir->close(dir);
		if (found) {
			return true;
		}
	}
	return false;
}

// No Golden Sun ROM found: where to copy it (any button goes on to the list).
static void _gsSeriesNoRom(struct GUIParams* params) {
	const char* lines[] = {
		"No encuentro la ROM de Golden Sun.",
		"Copia tu ROM a sd:/roms/gba/",
		"y vuelve a abrir Golden Sun 3D.",
		"",
		"Golden Sun ROM not found.",
		"Copy your ROM to sd:/roms/gba/",
		"and open Golden Sun 3D again.",
		"",
		"A: lista de juegos / game list",
	};
	_gsSeriesAsk(params, "Golden Sun 3D", lines, sizeof(lines) / sizeof(*lines));
}

int main(int argc, char* argv[]) {
	char initialPath[PATH_MAX] = { 0 };
	if (argc > 1) {
		strncpy(initialPath, argv[1], sizeof(PATH_MAX));
	} else {
		u8 hmac[0x20];
		memset(hmac, 0, sizeof(hmac));
		APT_ReceiveDeliverArg(initialPath, sizeof(initialPath), hmac, NULL, NULL);
	}
#ifdef __3DS__
	if (!initialPath[0]) {
		// Neither the frontend's launch argument nor APT_ReceiveDeliverArg
		// gave us a ROM (the common case: launched from a file browser that
		// doesn't pass one, real homebrew launcher included) -- read which
		// game to boot from a plain text file on the SD card instead of a
		// hardcoded path, so switching games (2026-10-17: added to compare
		// Golden Sun against Dragon Ball Z/Mario & Luigi for stereoscopic 3D)
		// is a one-line edit on the SD card, not a rebuild. First line of
		// the file, trailing newline/whitespace trimmed. Missing or empty:
		// the game list (2026-11-11; it used to boot Golden Sun).
		FILE* defaultRomFile = fopen("sdmc:/3ds/mgba/default_rom.txt", "r");
		if (defaultRomFile) {
			if (fgets(initialPath, sizeof(initialPath), defaultRomFile)) {
				// Windows Notepad may prepend a UTF-8 BOM, which would make the
				// path silently not match.
				if ((unsigned char) initialPath[0] == 0xEF && (unsigned char) initialPath[1] == 0xBB &&
					(unsigned char) initialPath[2] == 0xBF) {
					memmove(initialPath, initialPath + 3, strlen(initialPath + 3) + 1);
				}
				size_t len = strlen(initialPath);
				while (len > 0 && (initialPath[len - 1] == '\n' || initialPath[len - 1] == '\r' ||
					initialPath[len - 1] == ' ')) {
					initialPath[--len] = '\0';
				}
			}
			fclose(defaultRomFile);
		}
		// Without the file: the game list (Golden Sun is an entry there).
	}
#endif

	rotation.d.sample = _sampleRotation;
	rotation.d.readTiltX = _readTiltX;
	rotation.d.readTiltY = _readTiltY;
	rotation.d.readGyroZ = _readGyroZ;

	stream.videoDimensionsChanged = NULL;
	stream.postVideoFrame = NULL;
	stream.postAudioFrame = NULL;
	stream.postAudioBuffer = _postAudioBuffer;
	stream.audioRateChanged = _audioRateChanged;

	camera.d.startRequestImage = _startRequestImage;
	camera.d.stopRequestImage = _stopRequestImage;
	camera.d.requestImage = _requestImage;
	camera.buffer = NULL;
	camera.bufferSize = 0;
	camera.cam = SELECT_IN1;

	ptmuInit();
	mcuHwcInit();

	hasSound = NO_SOUND;
	if (!ndspInit()) {
		hasSound = DSP_SUPPORTED;
		ndspSetOutputMode(NDSP_OUTPUT_STEREO);
		ndspSetOutputCount(1);
		ndspChnReset(0);
		ndspChnSetFormat(0, NDSP_FORMAT_STEREO_PCM16);
		ndspChnSetInterp(0, NDSP_INTERP_NONE);
		ndspChnWaveBufClear(0);
		audioLeft = linearMemAlign(AUDIO_SAMPLES * DSP_BUFFERS * 2 * sizeof(int16_t), 0x80);
		memset(dspBuffer, 0, sizeof(dspBuffer));
		int i;
		for (i = 0; i < DSP_BUFFERS; ++i) {
			dspBuffer[i].data_pcm16 = &audioLeft[AUDIO_SAMPLES * i * 2];
			dspBuffer[i].nsamples = AUDIO_SAMPLES;
		}
	}

	gfxInit(GSP_BGR8_OES, GSP_BGR8_OES, true);

	u8 model = 0;
	cfguInit();
	CFGU_GetSystemModel(&model);
	if (model != CFG_MODEL_2DS) {
		gfxSetWide(true);
	}
	cfguExit();

	if (!_initGpu()) {
		outputTexture[0].data = NULL;
		_cleanup();
		return 1;
	}

	C3D_TexSetWrap(&upscaleBufferTex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
	C3D_TexSetFilter(&upscaleBufferTex, GPU_LINEAR, GPU_LINEAR);

	int i;
	for (i = 0; i < 2; ++i) {
		if (!C3D_TexInitVRAM(&outputTexture[i], GBA_OUTPUT_STRIDE, 256, GPU_RGB565)) {
			_cleanup();
			return 1;
		}
		C3D_TexSetWrap(&outputTexture[i], GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
		C3D_TexSetFilter(&outputTexture[i], GPU_NEAREST, GPU_NEAREST);
		void* outputTextureEnd = (u8*)outputTexture[i].data + GBA_OUTPUT_STRIDE * 256 * 2;

		// Zero texture data to make sure no garbage around the border interferes with filtering
		GX_MemoryFill(
				outputTexture[i].data, 0x0000, outputTextureEnd, GX_FILL_16BIT_DEPTH | GX_FILL_TRIGGER,
				NULL, 0, NULL, 0);
		gspWaitForPSC0();
	}

	if (!C3D_TexInitVRAM(&spriteTexture, 256, 256, GPU_RGBA5551)) {
		_cleanup();
		return 1;
	}
	C3D_TexSetWrap(&spriteTexture, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
	C3D_TexSetFilter(&spriteTexture, GPU_NEAREST, GPU_NEAREST);
	{
		void* spriteTexEnd = (u8*)spriteTexture.data + 256 * 256 * 2;
		GX_MemoryFill(spriteTexture.data, 0x0000, spriteTexEnd, GX_FILL_16BIT_DEPTH | GX_FILL_TRIGGER, NULL, 0, NULL, 0);
		gspWaitForPSC0();
	}
	spriteTexBuffer = linearMemAlign(256 * 256 * sizeof(uint16_t), 0x80);
	memset(spriteTexBuffer, 0, 256 * 256 * sizeof(uint16_t));
	// The renderer writes the sprite layer straight into it.
	gsSpriteTexRows = spriteTexBuffer;
	// Failing only leaves the minimap off.
	gsMinimapInit();

	struct GUIFont* font = GUIFontCreate();

	if (!font) {
		_cleanup();
		return 1;
	}
	outputBuffer = linearMemAlign(GBA_OUTPUT_STRIDE * 224 * sizeof(mColor), 0x80);
	// The two finished frames the renderer hands over (gsDisplay): it draws
	// the next one into outputBuffer / spriteTexBuffer meanwhile. Without
	// them (out of memory) the frontend shows those working buffers as before.
	{
		bool ok = true;
		int s;
		for (s = 0; s < 2; ++s) {
			mColor* frame = linearMemAlign(GBA_OUTPUT_STRIDE * GBA_VIDEO_VERTICAL_PIXELS * sizeof(mColor), 0x80);
			uint16_t* sprites = linearMemAlign(256 * 256 * sizeof(uint16_t), 0x80);
			if (frame) {
				memset(frame, 0, GBA_OUTPUT_STRIDE * GBA_VIDEO_VERTICAL_PIXELS * sizeof(mColor));
			}
			if (sprites) {
				memset(sprites, 0, 256 * 256 * sizeof(uint16_t));
			}
			ok = ok && frame && sprites;
			gsDisplay[s].spriteRows = sprites;
			gsDisplay[s].frame = frame;
		}
		if (!ok) {
			for (s = 0; s < 2; ++s) {
				if (gsDisplay[s].frame) {
					linearFree(gsDisplay[s].frame);
				}
				if (gsDisplay[s].spriteRows) {
					linearFree(gsDisplay[s].spriteRows);
				}
				gsDisplay[s].frame = NULL;
				gsDisplay[s].spriteRows = NULL;
			}
		}
	}

	struct mGUIRunner runner = {
		.params = {
			320, 240,
			font, "/",
			_drawStart, _drawEnd,
			_pollInput, _pollCursor,
			_batteryState,
			_guiPrepare, _guiFinish,
			_keyboardRun,
		},
		.keySources = (struct GUIInputKeys[]) {
			{
				.name = "3DS Input",
				.id = _3DS_INPUT,
				.keyNames = (const char*[]) {
					"A",
					"B",
					"Select",
					"Start",
					"D-Pad Right",
					"D-Pad Left",
					"D-Pad Up",
					"D-Pad Down",
					"R",
					"L",
					"X",
					"Y",
					0,
					0,
					"ZL",
					"ZR",
					0,
					0,
					0,
					0,
					0,
					0,
					0,
					0,
					"C-Stick Right",
					"C-Stick Left",
					"C-Stick Up",
					"C-Stick Down",
				},
				.nKeys = 28
			},
			{ .id = 0 }
		},
		.configExtra = (struct GUIMenuItem[]) {
#ifdef M_CORE_GBA
			{
				.title = "Sync",
				.data = GUI_V_S("threadedVideo.flushScanline"),
				.state = 0,
				.validStates = (const char*[]) {
					"Loose (faster, can tear)", "Strict (slower, less input lag)"
				},
				.stateMappings = (const struct GUIVariant[]) {
					GUI_V_I(0),
					GUI_V_I(-1),
				},
				.nStates = 2
			},
#endif

			{
				.title = "Screen mode",
				.data = GUI_V_S("screenMode"),
				.submenu = 0,
				.state = SM_PA_TOP,
				.validStates = (const char*[]) {
					"Pixel-Accurate/Bottom",
					"Aspect-Ratio Fit/Bottom",
					"Stretched/Bottom",
					"Pixel-Accurate/Top",
					"Aspect-Ratio Fit/Top",
					"Stretched/Top",
				},
				.nStates = 6
			},
			{
				.title = "Filtering",
				.data = GUI_V_S("filterMode"),
				.submenu = 0,
				.state = FM_LINEAR_3x,
				.validStates = (const char*[]) {
					NULL, // Disable choosing nearest neighbor; it always looks bad
					"Bilinear (smoother)",
					"Bilinear (pixelated)",
					"Bilinear (ultrasharp)",
				},
				.nStates = 4
			},
			{
				.title = "Screen darkening",
				.data = GUI_V_S("darkenMode"),
				.submenu = 0,
				.state = DM_NATIVE,
				.validStates = (const char*[]) {
					"None",
					"Dark",
					"Very dark",
					"Grayed",
				},
				.nStates = 4
			},
			{
				.title = "Color correction",
				.data = GUI_V_S("gsColorCorrection"),
				.submenu = 0,
				.state = 0,
				.validStates = (const char*[]) {
					"Off",
					"Soft",
					"Medium",
					"GBA LCD",
				},
				.nStates = 4
			},
			{
				.title = "Map on bottom screen",
				.data = GUI_V_S("gsMinimap"),
				.submenu = 0,
				.state = 1,
				.validStates = (const char*[]) {
					"Off",
					"On (Golden Sun)",
				},
				.nStates = 2
			},
			{
				.title = "Map sprites",
				.data = GUI_V_S("gsMinimapSprites"),
				.submenu = 0,
				.state = 1,
				.validStates = (const char*[]) {
					"None",
					"Objects",
					"Objects and people",
				},
				.nStates = 3
			},
			{
				.title = "Dialog boxes",
				.data = GUI_V_S("gsDialogStyle"),
				.submenu = 0,
				.state = 0,
				.validStates = (const char*[]) {
					"Normal",
					"No background",
					"Text only",
					"Semi-transparent",
				},
				.nStates = 4
			},
			{
				.title = "Windows on bottom screen",
				.data = GUI_V_S("gsUiField"),
				.submenu = 0,
				.state = 0,
				.validStates = (const char*[]) {
					"Off",
					"Dialogs",
					"Dialogs and menus",
					"Menus only",
				},
				.nStates = 4
			},
			{
				.title = "Battle windows on bottom",
				.data = GUI_V_S("gsUiBattle"),
				.submenu = 0,
				.state = 0,
				.validStates = (const char*[]) {
					"Off",
					"Menus (messages on top)",
					"Menus and messages",
				},
				.nStates = 3
			},
			{
				.title = "Battle effects in 3D",
				.data = GUI_V_S("gsFx3d"),
				.submenu = 0,
				.state = 0,
				.validStates = (const char*[]) {
					"Off",
					"Floating effects",
				},
				// Stored as before (2 = floating) so saved settings keep their meaning.
				.stateMappings = (const struct GUIVariant[]) {
					GUI_V_I(0),
					GUI_V_I(2),
				},
				.nStates = 2
			},
			{
				.title = "Battle letterbox",
				.data = GUI_V_S("gsBattleFill"),
				.submenu = 0,
				.state = 0,
				.validStates = (const char*[]) {
					"Original",
					"Full background",
				},
				.nStates = 2
			},
			{
				.title = "Random battles",
				.data = GUI_V_S("gsEncounters"),
				.submenu = 0,
				.state = 0,
				.validStates = (const char*[]) {
					"On",
					"50%",
					"25%",
					"Off",
				},
				// Stored as before (0 on, 1 off) so saved settings keep their meaning.
				.stateMappings = (const struct GUIVariant[]) {
					GUI_V_I(0),
					GUI_V_I(2),
					GUI_V_I(3),
					GUI_V_I(1),
				},
				.nStates = 4
			},
			{
				.title = "Battle rewards",
				.data = GUI_V_S("gsRewards"),
				.submenu = 0,
				.state = 0,
				.validStates = (const char*[]) {
					"x1 (normal)",
					"x1.5",
					"x2",
					"x3",
					"x4",
				},
				.nStates = 5
			},
			{
				.title = "Switches on bottom screen",
				.data = GUI_V_S("gsSwitches"),
				.submenu = 0,
				.state = 0,
				.validStates = (const char*[]) {
					"Show",
					"Hide",
				},
				.nStates = 2
			},
			{
				.title = "3D depth",
				.data = GUI_V_S("gsDepth"),
				.submenu = 0,
				.state = 2,
				.validStates = (const char*[]) {
					"Out of the screen",
					"Into the screen",
					"Half and half",
				},
				.nStates = 3
			},
			{
				.title = "Half and half: sprites",
				.data = GUI_V_S("gsDepthSprites"),
				.submenu = 0,
				.state = GS_DEPTH_SPRITES,
				.validStates = (const char*[]) {
					"100% in", "90% in", "80% in", "70% in", "60% in", "50% in", "40% in",
					"30% in", "20% in", "10% in", "At the screen", "10% out", "20% out", "30% out",
					"40% out", "50% out", "60% out", "70% out", "80% out", "90% out", "100% out",
				},
				.nStates = 21
			},
			{
				.title = "Half and half: background",
				.data = GUI_V_S("gsDepthIn"),
				.submenu = 0,
				.state = GS_DEPTH_PICTURE,
				.validStates = (const char*[]) {
					"0%", "10% in", "20% in", "30% in", "40% in", "50% in",
					"60% in", "70% in", "80% in", "90% in", "100% in",
				},
				.nStates = 11
			},
			{
				.title = "Music, enemies, team...",
				.data = GUI_V_S("gsExtras"),
				.submenu = 0,
				.state = 0,
				.validStates = (const char*[]) {
					"Hide",
					"Show",
				},
				.nStates = 2
			},
			{
				.title = "Field leader",
				.data = GUI_V_S("gsLeaderSprite"),
				.submenu = 0,
				.state = 0,
				.validStates = (const char*[]) {
					"Isaac",
					"First in party",
					"First, Isaac on stairs",
				},
				.nStates = 3
			},
			{
				.title = "Auto frameskip",
				.data = GUI_V_S("gsAutoFrameskip"),
				.submenu = 0,
				.state = 0,
				.validStates = (const char*[]) {
					"Off",
					"When slow",
				},
				.nStates = 2
			},
			{
				// What the sound does while the game runs below full speed.
				.title = "Slow audio",
				.data = GUI_V_S("gsSlowAudio"),
				.submenu = 0,
				.state = 0,
				.validStates = (const char*[]) {
					"Gaps",
					"Slowed down",
					"Stretched",
				},
				.nStates = 3
			},
			{
				.title = "Camera",
				.data = GUI_V_S("camera"),
				.submenu = 0,
				.state = 1,
				.validStates = (const char*[]) {
					"None",
					"Inner",
					"Outer",
				},
				.nStates = 3
			},
			{ .title = NULL } // the end: they're counted below
		},
		.setup = _setup,
		.teardown = NULL,
		.gameLoaded = _gameLoaded,
		.gameUnloaded = _gameUnloaded,
		.prepareForFrame = _prepareForFrame,
		.drawFrame = _drawFrame,
		.drawScreenshot = _drawScreenshot,
		.paused = _gameUnloaded,
		.unpaused = _gameLoaded,
		.incrementScreenMode = _incrementScreenMode,
		.setFrameLimiter = _setFrameLimiter,
		.pollGameInput = _pollGameInput,
		.running = _running
	};

#ifdef GS_EXIT_TRACE
	aptHook(&gsExitHook, _gsExitHook, NULL);
	GS_XT("---- start");
#endif
	while (runner.configExtra[runner.nConfigExtra].title) {
		++runner.nConfigExtra;
	}
	runner.autosave.pending = false;
	runner.autosave.running = true;
	runner.autosave.core = NULL;
	MutexInit(&runner.autosave.mutex);
	ConditionInit(&runner.autosave.cond);

	// Old 3DS: no core 2 for the threaded renderer, which then ran on the
	// emulation's core (about half of each frame's time in Golden Sun,
	// 2026-11-13). It goes on core 1 instead, with the app's share of that
	// core raised from 45% to 80%. sdmc:/3ds/mgba/old_single.on keeps the
	// old single-core setup, to compare.
	bool isNew3DS = false;
	APT_CheckNew3DS(&isNew3DS);
#ifdef GS_PERF_LOG
	// jittest.on: try the recompiler's executable memory once (gs_jit.c, jittest.log).
	{
		FILE* jt = fopen("sdmc:/3ds/mgba/jittest.on", "r");
		if (jt) {
			fclose(jt);
			extern void gsJitSelfTest(void);
			gsJitSelfTest();
		}
	}
#endif
	gsOld3DS = !isNew3DS;
	bool oldThreaded = false;
	if (!isNew3DS) {
		FILE* single = fopen("sdmc:/3ds/mgba/old_single.on", "r");
		oldThreaded = !single;
		if (single) {
			fclose(single);
		}
	}
	APT_SetAppCpuTimeLimit(oldThreaded ? 80 : 45);
	if (oldThreaded) {
		ctrThreadFallbackCore = 1;
	}
	runner.autosave.thread = threadCreate(mGUIAutosaveThread, &runner.autosave, 0x2000, 0x1F, 1, false);

	Thread thread2;
	if (ThreadCreate(&thread2, _core2Test, NULL) == 0) {
		core2 = true;
		ThreadJoin(&thread2);
	}

	mGUIInit(&runner, "3ds");

	_map3DSKey(&runner.params.keyMap, KEY_X, GUI_INPUT_CANCEL);
	_map3DSKey(&runner.params.keyMap, KEY_Y, mGUI_INPUT_SCREEN_MODE);
	_map3DSKey(&runner.params.keyMap, KEY_B, GUI_INPUT_BACK);
	_map3DSKey(&runner.params.keyMap, KEY_A, GUI_INPUT_SELECT);
	_map3DSKey(&runner.params.keyMap, KEY_UP, GUI_INPUT_UP);
	_map3DSKey(&runner.params.keyMap, KEY_DOWN, GUI_INPUT_DOWN);
	_map3DSKey(&runner.params.keyMap, KEY_LEFT, GUI_INPUT_LEFT);
	_map3DSKey(&runner.params.keyMap, KEY_RIGHT, GUI_INPUT_RIGHT);
	_map3DSKey(&runner.params.keyMap, KEY_CSTICK_UP, mGUI_INPUT_INCREASE_BRIGHTNESS);
	_map3DSKey(&runner.params.keyMap, KEY_CSTICK_DOWN, mGUI_INPUT_DECREASE_BRIGHTNESS);

	Result res = romfsInit();
	bool useRomfs = false;
	if (R_SUCCEEDED(res)) {
		useRomfs = mGUIGetRom(&runner, initialPath, sizeof(initialPath));
		if (!useRomfs) {
			romfsExit();
			GUIFontDestroy(font);
			_cleanup();
			return 1;
		}
	}

	GUIFileGroupActive = &_gsSeries;
	// The CIA with nothing to boot: the Golden Sun ROMs found, with the
	// series' menus (language question included); none: say where to copy
	// them, then the game list. The 3dsx opens the game list as before.
	bool askLang = false;
	if (!initialPath[0] && !useRomfs && !envIsHomebrew()) {
		if (_gsSeriesFind(runner.params.currentPath, initialPath, sizeof(initialPath))) {
			askLang = true;
		} else {
			mGUILoadInputMaps(&runner);
			_gsSeriesNoRom(&runner.params);
		}
	}
	// Booting a Golden Sun game: the series' menus pick which (backing out of
	// them leads to the game list).
	bool series = false;
#ifdef GS_AUTOPLAY
	if (_gsPgoRead(initialPath, sizeof(initialPath))) {
		useRomfs = false;
	} else
#endif
	if (initialPath[0] == '/' && !useRomfs) {
		const char* name = strrchr(initialPath, '/') + 1;
		char dirPath[PATH_MAX];
		size_t dirLen = name - initialPath - 1;
		if (!dirLen) {
			dirLen = 1; // the root, "/"
		}
		memcpy(dirPath, initialPath, dirLen);
		dirPath[dirLen] = '\0';
		int kind = _gsSeriesKind(dirPath, name);
		if (kind >= 0) {
			series = true;
			mGUILoadInputMaps(&runner);
			strlcpy(runner.params.currentPath, dirPath, PATH_MAX);
			// The language of the game booted: no question for it (the game
			// list's Golden Sun entry asks it).
			int lang = askLang ? -1 : kind == GS_SERIES_E1 || kind == GS_SERIES_E2;
			if (!_gsSeriesChooseLang(&runner.params, dirPath, initialPath, sizeof(initialPath), lang)) {
				initialPath[0] = '\0';
			}
		}
	}
	if (series && !initialPath[0]) {
		mGUIRunloop(&runner);
	} else if (initialPath[0] == '/' || useRomfs) {
		if (!series) {
			mGUILoadInputMaps(&runner);
		}
		mGUIRun(&runner, initialPath);
		// Leaving the game goes to the game list, not out of the app.
		mGUIRunloop(&runner);
	} else {
		mGUIRunloop(&runner);
	}

	GS_XT("main: runloop returned");
	mGUIDeinit(&runner);
	GS_XT("main: mGUIDeinit done");

	if (useRomfs) {
		romfsExit();
	}
	GUIFontDestroy(font);
	_cleanup();
	GS_XT("main: cleanup done, returning");
#ifdef MGBA_PGO_GENERATE
	__gcov_dump();
#endif
	gsDumpHistory();
	gsDumpPcHistogram();
	gsShadowDump();
	return 0;
}

// libctru's APT code calls this at start-up and after sleep to re-apply the
// New3DS speedup (CMakeLists.txt wraps it). Only once it was asked for: with
// it off, the call would just set the default, and Azahar in Old 3DS mode
// closes on that ptm:sysm command.
extern bool __ctru_speedup;
void __real___ctru_speedup_config(void);
void __wrap___ctru_speedup_config(void) {
	if (__ctru_speedup) {
		__real___ctru_speedup_config();
	}
}
