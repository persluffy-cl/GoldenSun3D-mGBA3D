/* Our "3D" mark over the "TM" of the Golden Sun logos on the start menu (the
 * screen after the title's Start) and in the copy of that logo shown on the
 * bottom screen in battles (gs-minimap.c). The title screens' own, larger TM
 * is handled in main.c (_gsTitleMark).
 *
 * Each spot is a box around the TM in the start menu's 240x160 picture. It is
 * only marked when the TM looks as expected: the background colour (sampled
 * just right of the box) all along the given clear strips around it, and a
 * plausible count of non-background pixels inside. The box is then filled
 * with the background and the letters drawn in the TM's brightest colour,
 * with an outline in its darkest. Works on RGB565 (the frame) or RGBA5551
 * (the logo texture) pixels; only the brightness differs. */
#ifndef GS_MARK3D_H
#define GS_MARK3D_H

#include <stdbool.h>
#include <stdint.h>

struct GsMarkRect {
	int16_t x0, y0, x1, y1;
};

struct GsMarkSpot {
	struct GsMarkRect box;
	struct GsMarkRect clear[3];
	int nClear;
	const char* const* glyph;
	int glyphW, glyphH;
	bool outline;
	int minOn, maxOn;
};

// Golden Sun / Reloaded's start menu: the TM under the medallion's right
// side, x 174-189, y 102-108 with its outline, 7-pixel letters.
static const char* const gsMark3DMid[9] = {
	"                ",
	" #####   #####  ",
	"     ##  ##  ## ",
	"     ##  ##  ## ",
	"  ####   ##  ## ",
	"     ##  ##  ## ",
	"     ##  ##  ## ",
	" #####   #####  ",
	"                ",
};

// La Edad Perdida / Reloaded 2's start menu: a tiny TM right of "SUN",
// x 167-173, y 69-73, 5-pixel letters without outline.
static const char* const gsMark3DTiny[5] = {
	"### ## ",
	"  # # #",
	" ## # #",
	"  # # #",
	"### ## ",
};

static const struct GsMarkSpot gsMarkSpots[] = {
	{ { 173, 101, 190, 109 }, { { 173, 110, 190, 111 }, { 191, 100, 192, 110 }, { 170, 104, 172, 109 } }, 3,
	  gsMark3DMid, 16, 9, true, 40, 150 },
	{ { 166, 69, 174, 73 }, { { 165, 67, 176, 68 }, { 175, 69, 176, 73 } }, 2,
	  gsMark3DTiny, 7, 5, false, 10, 40 },
};
#define GS_MARK_SPOTS ((int) (sizeof(gsMarkSpots) / sizeof(gsMarkSpots[0])))

static inline int gsMarkLuma(uint16_t c, bool rgba5551) {
	if (rgba5551) {
		return ((c >> 11) & 0x1F) * 2 + ((c >> 6) & 0x1F) * 2 + ((c >> 1) & 0x1F);
	}
	return ((c >> 11) & 0x1F) * 2 + ((c >> 6) & 0x1F) + (c & 0x1F);
}

static inline bool gsMarkSpot(uint16_t* px, int stride, bool rgba5551, const struct GsMarkSpot* s) {
	const struct GsMarkRect* b = &s->box;
	uint16_t bg = px[b->y0 * stride + b->x1 + 2];
	int x, y, k;
	for (k = 0; k < s->nClear; ++k) {
		const struct GsMarkRect* r = &s->clear[k];
		for (y = r->y0; y <= r->y1; ++y) {
			for (x = r->x0; x <= r->x1; ++x) {
				if (px[y * stride + x] != bg) {
					return false;
				}
			}
		}
	}
	int n = 0;
	uint16_t white = bg, dark = bg;
	int lw = -1, ld = 1 << 20;
	for (y = b->y0; y <= b->y1; ++y) {
		for (x = b->x0; x <= b->x1; ++x) {
			uint16_t c = px[y * stride + x];
			if (c == bg) {
				continue;
			}
			++n;
			int l = gsMarkLuma(c, rgba5551);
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
	if (n < s->minOn || n > s->maxOn) {
		return false;
	}
	for (y = b->y0; y <= b->y1; ++y) {
		for (x = b->x0; x <= b->x1; ++x) {
			px[y * stride + x] = bg;
		}
	}
	int ox = b->x0 + (b->x1 - b->x0 + 1 - s->glyphW) / 2;
	int oy = b->y0 + (b->y1 - b->y0 + 1 - s->glyphH) / 2;
	for (y = 0; y < s->glyphH; ++y) {
		for (x = 0; x < s->glyphW; ++x) {
			bool on = s->glyph[y][x] == '#';
			bool edge = false;
			if (!on && s->outline) {
				int dy, dx;
				for (dy = -1; dy <= 1 && !edge; ++dy) {
					for (dx = -1; dx <= 1; ++dx) {
						int yy = y + dy, xx = x + dx;
						if (yy >= 0 && yy < s->glyphH && xx >= 0 && xx < s->glyphW && s->glyph[yy][xx] == '#') {
							edge = true;
							break;
						}
					}
				}
			}
			if (on || edge) {
				px[(oy + y) * stride + ox + x] = on ? white : dark;
			}
		}
	}
	return true;
}

// Tries every spot; true if one was marked.
static inline bool gsMarkLogo(uint16_t* px, int stride, bool rgba5551) {
	int k;
	for (k = 0; k < GS_MARK_SPOTS; ++k) {
		if (gsMarkSpot(px, stride, rgba5551, &gsMarkSpots[k])) {
			return true;
		}
	}
	return false;
}

#endif
